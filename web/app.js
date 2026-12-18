'use strict';
(function () {
// ---------------------------------------------------------------- pure helpers
// (kept DOM-free so they can be unit-tested with node)

function esc(s) {
  return String(s == null ? '' : s).replace(/[&<>"']/g, function (c) {
    return { '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c];
  });
}

// conversation key: digits only, +86/86 prefix of an 11-digit mobile dropped
function pkey(p) {
  var d = String(p || '').replace(/[^\d]/g, '');
  if (d.length === 13 && d.slice(0, 2) === '86') d = d.slice(2);
  return d || String(p || '?');
}

function fmtNum(p) {
  var m = /^(\+?86)?(1\d{2})(\d{4})(\d{4})$/.exec(p || '');
  if (m) return (m[1] ? '+86 ' : '') + m[2] + ' ' + m[3] + ' ' + m[4];
  return p || '未知号码';
}

// sender signature such as 【招商银行】 at the start or end of the text
function sign(body) {
  var m = /^\s*【([^】]{1,16})】/.exec(body || '') || /【([^】]{1,16})】\s*$/.exec(body || '');
  return m ? m[1] : '';
}

var KW = /验证码|校验码|确认码|动态码|动态密码|随机码|激活码|安全码|认证码|授权码|登录码|取件码|提货码|提取码|口令|verification|verify|code|otp|passcode|one[- ]time|\bpin\b/gi;

// Find the verification code in an SMS: a 4–8 char token (digits, or letters
// mixed with digits) near a keyword. Returns {code,start,end} or null.
function findCode(text) {
  if (!text) return null;
  var kws = [], m;
  KW.lastIndex = 0;
  while ((m = KW.exec(text))) kws.push([m.index, m.index + m[0].length]);
  if (!kws.length) return null;
  var re = /[A-Za-z0-9]{4,8}/g, best = null, bestScore = 1e9;
  while ((m = re.exec(text))) {
    var tok = m[0], s = m.index, e = s + tok.length;
    if (s > 0 && /[A-Za-z0-9]/.test(text[s - 1])) continue;
    if (e < text.length && /[A-Za-z0-9]/.test(text[e])) continue;
    if (!/\d/.test(tok)) continue;
    var digits = /^\d+$/.test(tok);
    if (!digits && (!/[A-Za-z]/.test(tok) || /^\d+(am|pm|gb|mb|kb|g|m|k|h|s|x)$/i.test(tok))) continue;
    var before = text.slice(Math.max(0, s - 4), s), after = text.slice(e, e + 2);
    if (/尾号|末四位|末4位|卡号|账号|单号|编号|号码|手机|拨打?|致电|电话|热线|客服/.test(before)) continue;
    if (/^\s?[元年月日号时分秒天个条次%]/.test(after)) continue;
    if (/^[.:：\-\/]\d/.test(after) || /\d[.:：\-\/]$/.test(before)) continue;
    if (/[¥￥$]\s?$/.test(before)) continue;
    var dist = 1e9;
    for (var i = 0; i < kws.length; i++) {
      var k = kws[i];
      var d = k[1] <= s ? s - k[1] : (k[0] >= e ? k[0] - e + 4 : 1e9);
      if (d < dist) dist = d;
    }
    if (dist > 60) continue;
    var score = dist + (digits ? 0 : 3);
    if (score < bestScore) { bestScore = score; best = { code: tok, start: s, end: e }; }
  }
  return best;
}

var GSM = '@£$¥èéùìòÇ\nØø\rÅåΔ_ΦΓΛΩΠΨΣΘΞÆæßÉ !"#¤%&\'()*+,-./0123456789:;<=>?¡ABCDEFGHIJKLMNOPQRSTUVWXYZÄÖÑÜ§¿abcdefghijklmnopqrstuvwxyzäöñüà';
var GSMX = '^{}\\[~]|€\f';
// SMS segment estimate: GSM 7-bit 160/153, otherwise UCS-2 70/67
function segs(t) {
  var chars = Array.from(t || '');
  var units = 0, gsm = true;
  for (var i = 0; i < chars.length; i++) {
    var ch = chars[i];
    if (GSM.indexOf(ch) >= 0) units += 1;
    else if (GSMX.indexOf(ch) >= 0) units += 2;
    else { gsm = false; break; }
  }
  if (gsm) return { chars: chars.length, n: units <= 160 ? 1 : Math.ceil(units / 153) };
  var u = 0;
  for (var j = 0; j < chars.length; j++) u += chars[j].codePointAt(0) > 0xffff ? 2 : 1;
  return { chars: chars.length, n: u <= 70 ? 1 : Math.ceil(u / 67) };
}

function normNum(s) { return String(s || '').replace(/[\s\-()（）]/g, ''); }
function validNum(s) { return /^\+?\d+$/.test(s) && s.length >= 3 && s.length <= 20; }

if (typeof document === 'undefined') {
  if (typeof module !== 'undefined') module.exports = { esc: esc, pkey: pkey, fmtNum: fmtNum, sign: sign, findCode: findCode, segs: segs, normNum: normNum, validNum: validNum };
  return;
}

// ---------------------------------------------------------------- state
var D = document;
function $(id) { return D.getElementById(id); }
var LS = {
  get: function (k, d) { try { var v = localStorage.getItem(k); return v == null ? d : JSON.parse(v); } catch (e) { return d; } },
  set: function (k, v) { try { localStorage.setItem(k, JSON.stringify(v)); } catch (e) {} }
};
var S = {
  msgs: new Map(),      // id -> message from the server
  local: [],            // messages being sent / failed before reaching the store
  calls: new Map(),     // id -> call
  status: null,
  lastSms: 0, lastCall: 0,
  read: LS.get('dj.read', null),      // conversation key -> last read message id
  callSeen: LS.get('dj.callSeen', 0), // calls with id <= this are not "new missed"
  tab: 'sms', cur: null, curPeer: '', compose: false,
  sel: null,            // Set of selected message ids while selecting
  conn: 'connecting', ringing: null, netErr: ''
};
var seqN = 0;
var firstEver = !S.read;   // first visit on this device: treat existing SMS as read
if (!S.read) S.read = {};
var wide = window.matchMedia('(min-width:700px)');

// ---------------------------------------------------------------- time
function parseTs(s) { var t = Date.parse(s || ''); return isNaN(t) ? 0 : t; }
function pad(n) { return n < 10 ? '0' + n : '' + n; }
function hm(d) { return pad(d.getHours()) + ':' + pad(d.getMinutes()); }
function dayDiff(d) {
  var a = new Date(); a.setHours(0, 0, 0, 0);
  var b = new Date(d.getTime()); b.setHours(0, 0, 0, 0);
  return Math.round((a - b) / 864e5);
}
function fmtShort(t) {
  if (!t) return '';
  var d = new Date(t), dd = dayDiff(d);
  if (dd === 0) return hm(d);
  if (dd === 1) return '昨天';
  if (dd > 1 && dd < 7) return '星期' + '日一二三四五六'[d.getDay()];
  if (d.getFullYear() === new Date().getFullYear()) return (d.getMonth() + 1) + '月' + d.getDate() + '日';
  return d.getFullYear() + '/' + (d.getMonth() + 1) + '/' + d.getDate();
}
function fmtLong(t) {
  if (!t) return '';
  var d = new Date(t), dd = dayDiff(d);
  var day = dd === 0 ? '今天' : dd === 1 ? '昨天' :
    (d.getFullYear() === new Date().getFullYear() ? '' : d.getFullYear() + '年') + (d.getMonth() + 1) + '月' + d.getDate() + '日';
  return day + ' ' + hm(d);
}
function fmtDur(sec) {
  sec = Math.max(0, Math.round(sec));
  var d = Math.floor(sec / 86400), h = Math.floor(sec % 86400 / 3600), m = Math.floor(sec % 3600 / 60);
  if (d) return d + ' 天 ' + h + ' 小时';
  if (h) return h + ' 小时 ' + m + ' 分';
  if (m) return m + ' 分 ' + (sec % 60) + ' 秒';
  return sec + ' 秒';
}

// ---------------------------------------------------------------- data model
function codeOf(m) {
  if (m._code === undefined) m._code = m.dir === 'in' ? findCode(m.body) : null;
  return m._code;
}
function order(m) { return m.local ? 1e12 + m.seq : m.id; }

function convs() {
  var map = new Map();
  function add(m) {
    var k = pkey(m.peer), c = map.get(k);
    if (!c) map.set(k, c = { key: k, peer: m.peer, last: null, unread: 0, name: '', n: 0, ids: [] });
    c.n++;
    if (!m.local) c.ids.push(m.id);
    if (!c.last || order(m) > order(c.last)) c.last = m;
    if (m.dir === 'in') {
      if (!m.local && m.id > (S.read[k] || 0)) c.unread++;
      c.peer = m.peer;
      var s = sign(m.body);
      if (s) c.name = s;
    }
  }
  S.msgs.forEach(add);
  S.local.forEach(add);
  return Array.from(map.values()).sort(function (a, b) { return order(b.last) - order(a.last); });
}

function convMsgs(k) {
  var out = [];
  S.msgs.forEach(function (m) { if (pkey(m.peer) === k) out.push(m); });
  out.sort(function (a, b) { return a.id - b.id; });
  S.local.forEach(function (m) { if (pkey(m.peer) === k) out.push(m); });
  return out;
}

function convInfo(k) {
  var cs = convs();
  for (var i = 0; i < cs.length; i++) if (cs[i].key === k) return cs[i];
  return null;
}

function unreadTotal() {
  var n = 0;
  S.msgs.forEach(function (m) { if (m.dir === 'in' && m.id > (S.read[pkey(m.peer)] || 0)) n++; });
  return n;
}
function missedNew() {
  var n = 0;
  S.calls.forEach(function (c) { if (c.id > S.callSeen && c.end) n++; });
  return n;
}

function addMsg(m, live) {
  if (!m || typeof m.id !== 'number') return;
  var old = S.msgs.get(m.id);
  S.msgs.set(m.id, m);
  if (m.id > S.lastSms) S.lastSms = m.id;
  if (m.dir === 'out') S.local = S.local.filter(function (l) { return l.serverId !== m.id; });
  var k = pkey(m.peer);
  dirty.list = 1;
  if (k === S.cur) dirty.thread = 1;
  if (live && !old && m.dir === 'in') notifyNew(m, k);
  schedule();
}

function addCall(c) {
  if (!c || typeof c.id !== 'number') return;
  var old = S.calls.get(c.id) || { dir: 'in', answered: false };
  var n = { id: c.id, number: c.number, dir: c.dir || old.dir, start: c.start, end: c.end, answered: c.answered != null ? c.answered : old.answered };
  S.calls.set(c.id, n);
  if (c.id > S.lastCall) S.lastCall = c.id;
  dirty.calls = 1;
  schedule();
  return n;
}

// ---------------------------------------------------------------- network
function api(path, opt) {
  opt = opt || {};
  var ctl = typeof AbortController === 'function' ? new AbortController() : null;
  var timer = ctl ? setTimeout(function () { ctl.abort(); }, opt.timeout || 15000) : 0;
  var init = { method: opt.method || 'GET', cache: 'no-store', signal: ctl ? ctl.signal : undefined };
  if (opt.body != null) { init.body = opt.body; init.headers = { 'Content-Type': 'application/json' }; }
  return fetch(path, init).then(function (r) {
    return r.json().catch(function () { return null; }).then(function (j) {
      if (!r.ok || !j || j.ok === false) {
        var e = new Error((j && j.error) || ('HTTP ' + r.status));
        e.data = j; e.status = r.status;
        throw e;
      }
      return j;
    });
  }, function (e) {
    var x = new Error(e && e.name === 'AbortError' ? '请求超时' : '连不上模块');
    x.net = true;
    throw x;
  }).finally(function () { if (timer) clearTimeout(timer); });
}

function loadStatus() {
  return api('/api/status').then(function (j) { setStatus(j); });
}

function loadSms() {
  var guard = 0;
  function page() {
    return api('/api/sms?since=' + S.lastSms + '&limit=200').then(function (j) {
      var list = j.messages || [];
      list.forEach(function (m) { addMsg(m, false); });
      if (list.length >= 200 && ++guard < 200) return page();
    });
  }
  return page();
}

function loadCalls() {
  var since = S.lastCall;
  S.calls.forEach(function (c) { if (!c.end && c.id - 1 < since) since = c.id - 1; });
  return api('/api/calls?since=' + since + '&limit=500').then(function (j) {
    (j.calls || []).forEach(function (c) {
      var n = addCall(c);
      if (!n) return;
      if (!n.end && Date.now() - parseTs(n.start) < 90000) showRing(n);
      else if (n.end && S.ringing && S.ringing.id === n.id) endRing(n);
    });
  });
}

var syncing = null, syncAgain = false, firstSync = true;
function sync() {
  if (syncing) { syncAgain = true; return syncing; }
  syncing = Promise.all([loadStatus(), loadSms(), loadCalls()]).then(function () {
    setNet('');
    if (firstSync) { firstSync = false; fixReadState(); }
  }, function (e) {
    setNet(e.message || String(e));
  }).then(function () {
    syncing = null;
    if (syncAgain) { syncAgain = false; return sync(); }
  });
  return syncing;
}

// ids restart from 1 if the agent's store was wiped: forget stale read marks
function fixReadState() {
  var changed = false;
  if (firstEver) {
    S.msgs.forEach(function (m) { var k = pkey(m.peer); if (m.id > (S.read[k] || 0)) S.read[k] = m.id; });
    S.callSeen = S.lastCall;
    LS.set('dj.callSeen', S.callSeen);
    changed = true;
  }
  Object.keys(S.read).forEach(function (k) {
    if (S.read[k] > S.lastSms) { delete S.read[k]; changed = true; }
  });
  if (S.callSeen > S.lastCall) { S.callSeen = S.lastCall; LS.set('dj.callSeen', S.callSeen); }
  if (changed) LS.set('dj.read', S.read);
  dirty.list = dirty.badges = 1;
  schedule();
}

var es = null, lastEv = 0, retryT = 0, backoff = 2000;
function connect() {
  clearTimeout(retryT);
  if (es) { es.close(); es = null; }
  setConn('connecting');
  var x;
  try { x = new EventSource('/api/events'); } catch (e) { retryLater(); return; }
  es = x;
  x.onopen = function () {
    if (es !== x) return;
    backoff = 2000; lastEv = Date.now();
    setConn('live');
    sync();
  };
  x.onerror = function () {
    if (es !== x) return;
    if (x.readyState === 2) { setConn('offline'); retryLater(); }
    else setConn('connecting');   // the browser retries by itself
  };
  x.addEventListener('sms', function (e) {
    lastEv = Date.now();
    try { addMsg(JSON.parse(e.data), true); } catch (er) {}
  });
  x.addEventListener('call', function (e) {
    lastEv = Date.now();
    var ev; try { ev = JSON.parse(e.data); } catch (er) { return; }
    var c = addCall(ev);
    if (!c) return;
    if (ev.state === 'ringing') showRing(c); else endRing(c);
  });
  x.addEventListener('status', function (e) {
    lastEv = Date.now();
    try { setStatus(JSON.parse(e.data)); } catch (er) {}
  });
}
function retryLater() {
  clearTimeout(retryT);
  retryT = setTimeout(connect, backoff);
  backoff = Math.min(backoff * 2, 30000);
}
// status arrives every 30 s; if nothing came for a while the stream is dead
setInterval(function () {
  if (es && es.readyState === 1 && Date.now() - lastEv > 75000) connect();
}, 10000);

D.addEventListener('visibilitychange', function () {
  if (D.visibilityState !== 'visible') return;
  if (!es || es.readyState !== 1 || Date.now() - lastEv > 40000) connect();
  else sync();
  markRead();
});
window.addEventListener('pageshow', function (e) { if (e.persisted) connect(); });
window.addEventListener('online', function () { connect(); });

// ---------------------------------------------------------------- rendering
var dirty = { list: 1, thread: 1, calls: 1, status: 1, badges: 1 };
var schedT = 0;
function schedule() {
  if (!schedT) schedT = setTimeout(render, 30);
}
function render() {
  schedT = 0;
  if (dirty.list) renderList();
  if (dirty.thread) renderThread();
  if (dirty.calls) renderCalls();
  if (dirty.status) renderStatus();
  renderBadges();
  dirty = { list: 0, thread: 0, calls: 0, status: 0, badges: 0 };
  markRead();
}

function avatar(c) {
  var h = 0;
  for (var i = 0; i < c.key.length; i++) h = (h * 31 + c.key.charCodeAt(i)) % 360;
  var label = c.name ? Array.from(c.name)[0] : c.key.slice(-2);
  return '<div class="avatar" style="background:hsl(' + h + ',45%,52%)">' + esc(label) + '</div>';
}

function renderList() {
  var cs = convs(), el = $('list-sms');
  if (!cs.length) { el.innerHTML = '<div class="list-empty">' + (S.netErr ? '还没连上模块' : '还没有短信') + '</div>'; return; }
  el.innerHTML = cs.map(function (c) {
    var m = c.last, code = m.dir === 'in' ? codeOf(m) : null;
    var prev = (m.dir === 'out' ? (m.status === 'failed' ? '⚠︎ 发送失败：' : m.status === 'sending' ? '发送中：' : '我：') : '') + m.body;
    return '<div class="row' + (c.unread ? ' unread' : '') + (c.key === S.cur ? ' cur' : '') + '" data-key="' + esc(c.key) + '">' +
      avatar(c) + '<div class="row-main"><div class="row-top"><span class="row-name">' +
      esc(c.name || fmtNum(c.peer)) + '</span><span class="row-time">' + esc(fmtShort(parseTs(m.ts))) + '</span></div>' +
      '<div class="row-bot"><span class="row-prev">' + esc(prev) + '</span>' +
      (code ? '<span class="chip">' + esc(code.code) + '</span>' : '') +
      (c.unread ? '<span class="cnt">' + c.unread + '</span>' : '') + '</div></div></div>';
  }).join('');
}

function statusMeta(m) {
  if (m.dir !== 'out') {
    if (m.status === 'partial') return '<span class="err">长短信缺少分段，已拼接现有部分</span>';
    return '';
  }
  if (m.status === 'sending') return '<span class="spin"></span>发送中…';
  if (m.status === 'failed') {
    return '<span class="err">发送失败' + (m.error ? '：' + esc(m.error) : '') + '</span>' +
      '<button type="button" class="retry" data-retry="' + esc(String(m.id)) + '">重试</button>';
  }
  if (m.status === 'sent') return '已发送' + (m.parts > 1 ? ' · ' + m.parts + ' 段' : '');
  return esc(m.status || '');
}

var forceBottom = false;
function renderThread() {
  var th = $('thread'), empty = $('empty');
  var open = S.cur != null || S.compose;
  th.hidden = !open;
  empty.hidden = open;
  D.body.classList.toggle('open', open);
  if (!open) return;
  var info = S.cur != null ? convInfo(S.cur) : null;
  var peer = S.curPeer || (info && info.peer) || '';
  $('to-row').hidden = !S.compose;
  $('th-name').textContent = S.compose ? '新信息' : (info && info.name) || fmtNum(peer);
  $('th-sub').textContent = S.compose ? '' : (info && info.name ? fmtNum(peer) : '');
  $('btn-edit').hidden = S.compose;
  $('btn-edit').textContent = S.sel ? '完成' : '选择';
  $('composer').hidden = !!S.sel;
  $('selbar').hidden = !S.sel;
  var box = $('msgs');
  box.classList.toggle('selmode', !!S.sel);
  var atBottom = box.scrollHeight - box.scrollTop - box.clientHeight < 80;
  var list = S.cur != null ? convMsgs(S.cur) : [];
  if (!list.length) {
    box.innerHTML = '<div class="list-empty">' + (S.compose ? '输入号码和内容后发送' : '还没有短信，在下面输入发送') + '</div>';
  } else {
    var html = [], prevT = 0;
    list.forEach(function (m) {
      var t = parseTs(m.ts);
      if (t && (!prevT || t - prevT > 15 * 60000)) html.push('<div class="sep">' + esc(fmtLong(t)) + '</div>');
      if (t) prevT = t;
      var code = codeOf(m), body;
      if (code) body = esc(m.body.slice(0, code.start)) + '<mark>' + esc(code.code) + '</mark>' + esc(m.body.slice(code.end));
      else body = esc(m.body);
      var id = String(m.id);
      var sel = S.sel && S.sel.has(id);
      var meta = statusMeta(m);
      if (m.dir === 'in' && m.parts > 1 && m.status !== 'partial') meta = '长短信 · ' + m.parts + ' 段';
      html.push('<div class="m ' + (m.dir === 'out' ? 'out' : 'in') + (m.status === 'failed' ? ' failed' : '') + (sel ? ' sel' : '') +
        '" data-id="' + esc(id) + '"><span class="check"></span><div class="m-wrap"><div class="bub">' + body + '</div>' +
        (code ? '<button type="button" class="copy" data-copy="' + esc(code.code) + '">复制验证码 ' + esc(code.code) + '</button>' : '') +
        (meta ? '<div class="meta">' + meta + '</div>' : '') + '</div></div>');
    });
    box.innerHTML = html.join('');
  }
  if (atBottom || forceBottom) box.scrollTop = box.scrollHeight;
  forceBottom = false;
  if (S.sel) {
    $('sel-count').textContent = S.sel.size ? '已选 ' + S.sel.size + ' 条' : '点按短信来选择';
    $('sel-copy').disabled = !S.sel.size;
    $('sel-del').disabled = !S.sel.size;
  }
  updateComposer();
}

function renderCalls() {
  var el = $('list-calls');
  var list = Array.from(S.calls.values()).sort(function (a, b) { return b.id - a.id; });
  if (!list.length) { el.innerHTML = '<div class="list-empty">没有来电记录</div>'; return; }
  el.innerHTML = list.map(function (c) {
    var st = parseTs(c.start), en = parseTs(c.end);
    var ring = !c.end;
    var sub = ring ? '正在响铃…' : (c.answered ? '已接听' : '未接来电') + (st && en ? ' · 响铃 ' + fmtDur((en - st) / 1000) : '');
    return '<div class="row' + (ring ? '' : ' missed') + '" data-num="' + esc(c.number || '') + '">' +
      '<div class="call-ico' + (ring ? ' ring' : '') + '"><svg viewBox="0 0 24 24" class="ico"><path d="M6.6 10.8a15.1 15.1 0 0 0 6.6 6.6l2.2-2.2c.3-.3.7-.4 1-.2 1.1.4 2.3.6 3.6.6.6 0 1 .4 1 1V20c0 .6-.4 1-1 1A17 17 0 0 1 3 4c0-.6.4-1 1-1h3.5c.6 0 1 .4 1 1 0 1.3.2 2.5.6 3.6.1.3 0 .7-.2 1z"/></svg></div>' +
      '<div class="row-main"><div class="row-top"><span class="row-name">' + esc(fmtNum(c.number)) + '</span>' +
      '<span class="row-time">' + esc(fmtShort(st)) + '</span></div><div class="row-bot"><span class="row-prev">' + esc(sub) +
      (st ? ' · ' + esc(fmtLong(st)) : '') + '</span></div></div></div>';
  }).join('');
}

function barsHtml(n) {
  var h = '';
  for (var i = 0; i < 5; i++) h += '<i class="' + (n != null && i < n ? 'on' : '') + '" style="height:' + (20 + i * 20) + '%"></i>';
  return '<span class="bars">' + h + '</span>';
}
function v(x, unit) { return x == null || x === '' ? '—' : x + (unit ? ' ' + unit : ''); }
function q(x, good, mid) { return x == null ? '' : x >= good ? 'q-good' : x >= mid ? 'q-mid' : 'q-bad'; }
function kv(k, val, cls) { return '<div class="kv"><span>' + esc(k) + '</span><span class="' + (cls || '') + '">' + esc(val) + '</span></div>'; }
function yn(b, y, n) { return b == null ? '—' : b ? y : n; }

function renderStatus() {
  var el = $('status-view'), s = S.status;
  var connTxt = { live: '实时连接中', connecting: '正在连接…', offline: '已断开，稍后重试' }[S.conn];
  if (!s) { el.innerHTML = '<div class="list-empty">' + esc(S.netErr || '正在读取…') + '</div>'; return; }
  var m = s.modem || {}, d = s.data || {}, a = s.agent || {};
  el.innerHTML =
    '<div class="card"><div class="big">' + barsHtml(m.bars) + '<div><b>' + esc(v(m.operator)) + '</b><div class="who-sub">' +
    esc([m.rat, m.band].filter(Boolean).join(' ') || '—') + ' · ' + esc(yn(m.registered, '已注册', '未注册')) + '</div></div></div>' +
    kv('信号', m.bars == null ? '—' : m.bars + ' / 5 格') +
    kv('RSRP', v(m.rsrp, 'dBm'), q(m.rsrp, -95, -110)) +
    kv('RSRQ', v(m.rsrq, 'dB'), q(m.rsrq, -10, -15)) +
    kv('SINR', v(m.sinr, 'dB'), q(m.sinr, 13, 0)) +
    kv('RSSI', v(m.rssi, 'dBm')) +
    kv('IMS / VoLTE', yn(m.ims, '已注册', '未注册')) + '</div>' +
    '<div class="card"><h2>数据连接</h2>' +
    kv('状态', yn(d.connected, '已连接', '未连接'), d.connected ? 'q-good' : d.connected === false ? 'q-bad' : '') +
    kv('IPv4', v(d.ipv4)) + '</div>' +
    '<div class="card"><h2>djagent</h2>' +
    kv('版本', v(a.version)) +
    kv('内存 (RSS)', a.rss_kb == null ? '—' : (a.rss_kb / 1024).toFixed(1) + ' MB') +
    kv('已存短信', v(a.sms_count, '条')) +
    kv('已存来电', v(a.call_count, '条')) +
    kv('模块短信存储', a.me_used == null ? '—' : a.me_used + ' / ' + v(a.me_total)) +
    kv('数据目录', v(a.store_dir)) +
    kv('运行时长', s.uptime_s == null ? '—' : fmtDur(s.uptime_s)) +
    kv('模块时间', s.time ? fmtLong(parseTs(s.time)) + ':' + pad(new Date(parseTs(s.time)).getSeconds()) : '—') + '</div>' +
    '<div class="card"><h2>本页</h2>' + kv('推送', connTxt) +
    '<div class="kv"><span>页面</span><span><button type="button" class="text-btn" id="btn-reload">重新加载</button></span></div></div>';
}

function renderSig() {
  var m = (S.status && S.status.modem) || {};
  $('sig').innerHTML = barsHtml(m.bars) + '<span>' + esc([m.operator, m.rat].filter(Boolean).join(' ') || '—') + '</span>' +
    '<span class="dot ' + S.conn + '"></span>';
}

function renderBadges() {
  var u = unreadTotal(), miss = missedNew();
  var b1 = $('badge-sms'), b2 = $('badge-calls');
  b1.hidden = !u; b1.textContent = u > 99 ? '99+' : u;
  b2.hidden = !miss; b2.textContent = miss;
  if (S.ringing) D.title = '📞 来电 ' + fmtNum(S.ringing.number);
  else D.title = (u ? '(' + u + ') ' : '') + '4G 短信';
  var w = $('netwarn');
  w.hidden = !S.netErr;
  w.textContent = S.netErr ? S.netErr + '，正在重试…' : '';
}

function setStatus(s) { if (s && typeof s === 'object') { S.status = s; dirty.status = 1; renderSig(); pushFromStatus(s); schedule(); } }
var connWarnT = 0;
function setConn(c) {
  S.conn = c;
  if (c === 'live') { clearTimeout(connWarnT); connWarnT = 0; }
  else if (!connWarnT) {   // onerror repeats on every retry: start the timer only once
    connWarnT = setTimeout(function () { connWarnT = 0; if (S.conn !== 'live') setNet('和模块的连接断开了'); }, 5000);
  }
  renderSig();
  dirty.status = 1;
  schedule();
}
function setNet(err) { if (S.netErr !== err) { S.netErr = err; dirty.list = dirty.status = 1; schedule(); } }

function threadVisible() {
  return S.cur != null && !S.compose && D.visibilityState === 'visible' && (wide.matches || D.body.classList.contains('open'));
}
function markRead() {
  if (S.tab === 'calls' && D.visibilityState === 'visible' && S.callSeen !== S.lastCall) {
    S.callSeen = S.lastCall;
    LS.set('dj.callSeen', S.callSeen);
    dirty.badges = 1;
  }
  if (!threadVisible()) return;
  var max = S.read[S.cur] || 0, changed = false;
  S.msgs.forEach(function (m) { if (m.dir === 'in' && m.id > max && pkey(m.peer) === S.cur) { max = m.id; changed = true; } });
  if (!changed) return;
  S.read[S.cur] = max;
  LS.set('dj.read', S.read);
  dirty.list = 1;
  schedule();
}

// ---------------------------------------------------------------- UI helpers
var toastT = 0, toastFn = null;
function toast(text, ms, onTap) {
  var el = $('toast');
  el.textContent = text;
  el.hidden = false;
  toastFn = onTap || null;
  clearTimeout(toastT);
  toastT = setTimeout(function () { el.hidden = true; toastFn = null; }, ms || 2500);
}
$('toast').addEventListener('click', function () {
  var f = toastFn;
  $('toast').hidden = true;
  toastFn = null;
  if (f) f();
});

function shortTxt(t) { t = String(t); return t.length > 24 ? t.slice(0, 24) + '…' : t; }

// navigator.clipboard needs a secure context; http://192.168.225.1 is not one.
function copyText(t) {
  if (navigator.clipboard && window.isSecureContext) {
    navigator.clipboard.writeText(t).then(function () { toast('已复制：' + shortTxt(t)); }, function () { legacyCopy(t); });
    return;
  }
  legacyCopy(t);
}
function legacyCopy(t) {
  var prev = D.activeElement;
  var ta = D.createElement('textarea');
  ta.value = t;
  ta.setAttribute('readonly', '');
  ta.style.cssText = 'position:fixed;top:0;left:0;width:1px;height:1px;opacity:0;font-size:16px;border:0;padding:0';
  D.body.appendChild(ta);
  var ok = false;
  try {
    ta.select();
    ta.setSelectionRange(0, t.length);
    ok = D.execCommand('copy');
  } catch (e) { ok = false; }
  D.body.removeChild(ta);
  if (prev && prev.focus && prev !== D.body) { try { prev.focus({ preventScroll: true }); } catch (e) {} }
  if (ok) toast('已复制：' + shortTxt(t));
  else showCopyBox(t);
}
function showCopyBox(t) {
  var box = $('copybox'), inp = $('copybox-input');
  inp.value = t;
  box.hidden = false;
  setTimeout(function () { inp.focus(); inp.select(); inp.setSelectionRange(0, t.length); }, 50);
}
$('copybox-ok').addEventListener('click', function () { $('copybox').hidden = true; });

function notifyNew(m, k) {
  if (k === S.cur && threadVisible()) return;
  var c = convInfo(k), name = (c && c.name) || fmtNum(m.peer), code = codeOf(m);
  if (code) toast(name + ' 验证码 ' + code.code + ' · 点按复制', 8000, function () { copyText(code.code); });
  else toast('新短信 · ' + name + '：' + shortTxt(m.body), 5000, function () { switchTab('sms'); openConv(k, m.peer); });
}

var ringHideT = 0;
function showRing(c) {
  clearTimeout(ringHideT);
  S.ringing = c;
  $('callbar-text').textContent = '来电：' + fmtNum(c.number) + '，正在响铃';
  $('callbar').classList.remove('ended');
  $('callbar').hidden = false;
  dirty.badges = 1;
  schedule();
}
function endRing(c) {
  if (!S.ringing || S.ringing.id !== c.id) return;
  S.ringing = null;
  $('callbar-text').textContent = '未接来电：' + fmtNum(c.number);
  $('callbar').classList.add('ended');
  clearTimeout(ringHideT);
  ringHideT = setTimeout(function () { $('callbar').hidden = true; }, 5000);
  dirty.badges = 1;
  schedule();
}
$('callbar').addEventListener('click', function () {
  var num = S.ringing ? S.ringing.number : null;
  $('callbar').hidden = true;
  if (num) { switchTab('sms'); openConv(pkey(num), num); }
  else switchTab('calls');
});

// ---------------------------------------------------------------- navigation
function switchTab(t) {
  S.tab = t;
  Array.prototype.forEach.call(D.querySelectorAll('.tabs button'), function (b) { b.classList.toggle('on', b.getAttribute('data-tab') === t); });
  $('pane-sms').hidden = t !== 'sms';
  $('pane-calls').hidden = t !== 'calls';
  $('pane-status').hidden = t !== 'status';
  $('side-title').textContent = { sms: '短信', calls: '来电', status: '状态' }[t];
  $('btn-new').style.visibility = t === 'sms' ? 'visible' : 'hidden';
  if (t === 'calls' && S.callSeen !== S.lastCall) { S.callSeen = S.lastCall; LS.set('dj.callSeen', S.callSeen); }
  if (t === 'status') loadPush();
  dirty.badges = 1;
  schedule();
}

function openConv(k, peer) {
  var wasOpen = D.body.classList.contains('open');
  S.sel = null;
  S.compose = false;
  S.cur = k;
  var info = convInfo(k);
  S.curPeer = (info && info.peer) || peer || k;
  if (!wide.matches && !wasOpen) { try { history.pushState({ c: k }, ''); } catch (e) {} }
  forceBottom = true;
  dirty.thread = dirty.list = 1;
  render();
}
function openCompose() {
  var wasOpen = D.body.classList.contains('open');
  S.sel = null;
  S.compose = true;
  S.cur = null;
  S.curPeer = '';
  $('to-input').value = '';
  if (!wide.matches && !wasOpen) { try { history.pushState({ c: '' }, ''); } catch (e) {} }
  dirty.thread = dirty.list = 1;
  render();
  $('to-input').focus();
}
function closeConv() {
  S.sel = null;
  S.compose = false;
  S.cur = null;
  dirty.thread = dirty.list = 1;
  render();
}
window.addEventListener('popstate', function (e) {
  if (!e.state || e.state.c == null) closeConv();
});
$('btn-back').addEventListener('click', function () {
  if (history.state && history.state.c != null) history.back();
  else closeConv();
});

// ---------------------------------------------------------------- composer
function updateComposer() {
  var t = $('input').value, sg = segs(t);
  var to = S.compose ? normNum($('to-input').value) : S.curPeer;
  var over = sg.chars > 1000;
  var c = $('counter');
  c.textContent = sg.chars ? sg.chars + ' / 1000 字 · ' + sg.n + ' 条短信' : '';
  c.classList.toggle('over', over);
  $('btn-send').disabled = !t.trim() || over || !validNum(to);
}
function autoGrow() {
  var el = $('input');
  el.style.height = 'auto';
  el.style.height = Math.min(el.scrollHeight, 140) + 'px';
}
$('input').addEventListener('input', function () { autoGrow(); updateComposer(); });
$('to-input').addEventListener('input', updateComposer);
$('input').addEventListener('keydown', function (e) {
  if (e.key === 'Enter' && !e.shiftKey && !e.isComposing && e.keyCode !== 229) {
    e.preventDefault();
    doSend();
  }
});
$('btn-send').addEventListener('click', doSend);

function doSend() {
  var body = $('input').value;
  if (!body.trim()) return;
  var to = S.compose ? normNum($('to-input').value) : S.curPeer;
  if (!validNum(to)) { toast('号码只能是数字（可带 +），3–20 位'); return; }
  if (segs(body).chars > 1000) { toast('短信最多 1000 字'); return; }
  $('input').value = '';
  autoGrow();
  if (S.compose) openConv(pkey(to), to);
  sendMsg(to, body);
  updateComposer();
}

function sendMsg(to, body) {
  var loc = { local: true, seq: ++seqN, id: 'L' + seqN, peer: to, dir: 'out', ts: new Date().toISOString(),
    body: body, parts: segs(body).n, status: 'sending' };
  S.local.push(loc);
  forceBottom = true;
  dirty.list = dirty.thread = 1;
  schedule();
  function done(j, err) {
    if (j && typeof j.id === 'number') {
      loc.serverId = j.id;
      if (S.msgs.has(j.id)) S.local = S.local.filter(function (l) { return l !== loc; });
      else { loc.status = j.ok ? 'sent' : 'failed'; loc.error = j.ok ? '' : (j.error || ''); }
      // the store copy arrives as an "sms" event (or with the next sync)
      if (!S.msgs.has(j.id)) setTimeout(function () { if (S.local.indexOf(loc) >= 0) sync(); }, 3000);
    } else {
      loc.status = 'failed';
      loc.error = err || '发送失败';
    }
    if (!j || !j.ok) toast('发送失败：' + ((j && j.error) || err || '未知错误'), 4000);
    dirty.list = 1;
    if (pkey(to) === S.cur) dirty.thread = 1;
    schedule();
  }
  api('/api/sms/send', { method: 'POST', body: JSON.stringify({ to: to, body: body }), timeout: 90000 })
    .then(function (j) { done(j, ''); }, function (e) { done(e.data, e.message); });
}

function retry(id) {
  var m = null;
  S.local.forEach(function (l) { if (String(l.id) === id) m = l; });
  if (m) S.local = S.local.filter(function (l) { return l !== m; });
  else m = S.msgs.get(Number(id));
  if (!m) return;
  sendMsg(m.peer, m.body);
}

// ---------------------------------------------------------------- selection / delete
function enterSel(id) {
  S.sel = new Set();
  if (id) S.sel.add(id);
  dirty.thread = 1;
  schedule();
}
function exitSel() { S.sel = null; dirty.thread = 1; schedule(); }
$('btn-edit').addEventListener('click', function () { if (S.sel) exitSel(); else enterSel(null); });
$('sel-all').addEventListener('click', function () {
  var all = convMsgs(S.cur).map(function (m) { return String(m.id); });
  var full = all.every(function (id) { return S.sel.has(id); });
  S.sel = new Set(full ? [] : all);
  dirty.thread = 1;
  schedule();
});
$('sel-copy').addEventListener('click', function () {
  var txt = convMsgs(S.cur).filter(function (m) { return S.sel.has(String(m.id)); })
    .map(function (m) { return m.body; }).join('\n\n');
  if (txt) copyText(txt);
});
$('sel-del').addEventListener('click', function () {
  var ids = Array.from(S.sel);
  if (!ids.length) return;
  if (!confirm('删除选中的 ' + ids.length + ' 条短信？只删 djagent 里保存的记录，删除后不能恢复。')) return;
  deleteIds(ids);
});

function deleteIds(ids) {
  var server = [], locals = [];
  ids.forEach(function (id) { if (/^L/.test(id)) locals.push(id); else server.push(Number(id)); });
  S.local = S.local.filter(function (l) { return locals.indexOf(l.id) < 0; });
  var finish = function () {
    S.sel = null;
    if (S.cur != null && !convMsgs(S.cur).length) closeConv();
    dirty.list = dirty.thread = dirty.badges = 1;
    schedule();
  };
  if (!server.length) { finish(); return; }
  api('/api/sms/delete', { method: 'POST', body: JSON.stringify({ ids: server }) }).then(function (j) {
    server.forEach(function (id) { S.msgs.delete(id); });
    toast('已删除 ' + j.deleted + ' 条');
    finish();
  }, function (e) {
    toast('删除失败：' + e.message, 4000);
    finish();
  });
}

// long press: pointer held 500 ms without moving
function longPress(container, selector, onLong) {
  var timer = 0, sx = 0, sy = 0, target = null;
  container.addEventListener('pointerdown', function (e) {
    var t = e.target.closest(selector);
    if (!t || e.button > 0) return;
    target = t; sx = e.clientX; sy = e.clientY;
    clearTimeout(timer);
    timer = setTimeout(function () { timer = 0; container._suppressClick = Date.now(); onLong(target); }, 500);
  });
  function cancel() { clearTimeout(timer); timer = 0; }
  container.addEventListener('pointermove', function (e) { if (timer && Math.abs(e.clientX - sx) + Math.abs(e.clientY - sy) > 10) cancel(); });
  container.addEventListener('pointerup', cancel);
  container.addEventListener('pointercancel', cancel);
  container.addEventListener('contextmenu', function (e) {
    var t = e.target.closest(selector);
    if (!t) return;
    e.preventDefault();
    if (timer) { cancel(); container._suppressClick = Date.now(); onLong(t); }
    else if (!container._suppressClick || Date.now() - container._suppressClick > 800) { container._suppressClick = Date.now(); onLong(t); }
  });
}
function suppressed(el) { return el._suppressClick && Date.now() - el._suppressClick < 800; }

var msgsEl = $('msgs');
longPress(msgsEl, '.m', function (t) {
  var id = t.getAttribute('data-id');
  if (S.sel) { S.sel.add(id); dirty.thread = 1; schedule(); } else enterSel(id);
});
msgsEl.addEventListener('click', function (e) {
  var b = e.target.closest('[data-copy]');
  if (b) { copyText(b.getAttribute('data-copy')); return; }
  b = e.target.closest('[data-retry]');
  if (b) { retry(b.getAttribute('data-retry')); return; }
  if (suppressed(msgsEl)) return;
  var m = e.target.closest('.m');
  if (S.sel && m) {
    var id = m.getAttribute('data-id');
    if (S.sel.has(id)) S.sel.delete(id); else S.sel.add(id);
    dirty.thread = 1;
    schedule();
  }
});

var listEl = $('list-sms');
longPress(listEl, '.row', function (row) {
  var k = row.getAttribute('data-key'), c = convInfo(k);
  if (!c) return;
  if (confirm('删除与「' + (c.name || fmtNum(c.peer)) + '」的全部 ' + c.n + ' 条短信？删除后不能恢复。')) {
    var ids = convMsgs(k).map(function (m) { return String(m.id); });
    if (S.cur === k) S.cur = null;
    deleteIds(ids);
  }
});
listEl.addEventListener('click', function (e) {
  if (suppressed(listEl)) return;
  var row = e.target.closest('.row');
  if (row) openConv(row.getAttribute('data-key'));
});
$('list-calls').addEventListener('click', function (e) {
  var row = e.target.closest('.row');
  if (!row) return;
  var num = row.getAttribute('data-num');
  if (!num) return;
  switchTab('sms');
  openConv(pkey(num), num);
});
$('status-view').addEventListener('click', function (e) {
  if (e.target.id === 'btn-reload') location.reload();
});
Array.prototype.forEach.call(D.querySelectorAll('.tabs button'), function (b) {
  b.addEventListener('click', function () { switchTab(b.getAttribute('data-tab')); });
});
$('btn-new').addEventListener('click', openCompose);
$('sig').addEventListener('click', function () { switchTab('status'); });

// iOS: keep the composer above the on-screen keyboard
if (window.visualViewport) {
  var vv = window.visualViewport;
  var fit = function () {
    D.documentElement.style.setProperty('--app-h', vv.height + 'px');
    if (window.scrollY) window.scrollTo(0, 0);
  };
  vv.addEventListener('resize', fit);
  fit();
}
var onWide = function () { dirty.thread = 1; schedule(); };
if (wide.addEventListener) wide.addEventListener('change', onWide); else if (wide.addListener) wide.addListener(onWide);

// ---------------------------------------------------------------- push (Bark)
// A static card under the status view (renderStatus rebuilds only #status-view,
// so the input keeps what the user is typing).
var P = { cfg: null, testId: 0, testing: false };
function loadPush() {
  return api('/api/push').then(setPush, function (e) { $('push-state').textContent = '读取失败：' + e.message; });
}
function setPush(j) { if (j && typeof j === 'object') { P.cfg = j; renderPush(); } }
function renderPush() {
  var c = P.cfg;
  if (!c) return;
  var st = !c.has_key ? '未设置' : !c.enabled ? '已关闭' : '已开启';
  if (c.has_key) st += ' · key ' + c.key;
  if (c.server && c.server !== 'https://api.day.app') st += ' · ' + c.server;
  if (c.queued) st += ' · ' + c.queued + ' 条待发' + (c.retry_in_s ? '（' + c.retry_in_s + ' 秒后重试）' : '');
  $('push-state').textContent = st;
  $('push-state').className = c.has_key && c.enabled ? 'q-good' : '';
  ['enabled', 'sms', 'call', 'body'].forEach(function (k) { $('push-' + k).checked = !!c[k]; });
  $('push-key').placeholder = c.has_key ? '已保存 key ' + c.key + '，要换就粘贴新的地址' : '粘贴 Bark 里的地址，例如 https://api.day.app/…';
  var last = $('push-last');
  if (c.last_error) {
    last.textContent = '失败：' + c.last_error + (c.last_error_at ? '（' + fmtLong(parseTs(c.last_error_at)) + '）' : '');
    last.className = 'q-bad';
  } else if (c.last_ok) {
    last.textContent = '成功（' + fmtLong(parseTs(c.last_ok)) + '）';
    last.className = 'q-good';
  } else {
    last.textContent = '还没有推送过';
    last.className = '';
  }
  $('push-test').disabled = P.testing || !c.has_key;
}
// status events every 30 s carry agent.push: keep the summary fresh
function pushFromStatus(s) {
  var p = s && s.agent && s.agent.push;
  if (!p || !P.cfg) return;
  P.cfg.enabled = p.enabled; P.cfg.has_key = p.has_key; P.cfg.queued = p.queued;
  P.cfg.last_ok = p.last_ok;
  if (p.last_error !== P.cfg.last_error) P.cfg.last_error_at = p.last_error ? s.time : null;
  P.cfg.last_error = p.last_error;
  renderPush();
}
function savePush(patch, okMsg) {
  return api('/api/push', { method: 'POST', body: JSON.stringify(patch) }).then(function (j) {
    setPush(j);
    if (okMsg) toast(okMsg);
    return true;
  }, function (e) {
    toast('保存失败：' + e.message, 5000);
    renderPush();   // put the switches back
    return false;
  });
}
function savePushKey() {
  var v = $('push-key').value.trim();
  if (!v) { toast('先粘贴 Bark 里的推送地址'); return Promise.resolve(false); }
  return savePush({ key: v, enabled: true }, '已保存，可以点「发送测试推送」试试').then(function (ok) {
    if (ok) $('push-key').value = '';
    return ok;
  });
}
function testPush() {
  if (P.testing) return Promise.resolve();
  var res = $('push-test-res');
  P.testing = true;
  res.textContent = '发送中…';
  res.className = '';
  renderPush();
  var t0 = Date.now();
  function done(text, cls) {
    P.testing = false;
    res.textContent = text;
    res.className = cls;
    renderPush();
  }
  return api('/api/push/test', { method: 'POST', body: '{}' }).then(function (j) {
    P.testId = j.test_id;
    return new Promise(function (resolve) {
      (function poll() {
        setTimeout(function () {
          api('/api/push').then(function (c) {
            setPush(c);
            var t = c.test;
            if (t && t.id === P.testId && t.state !== 'pending') {
              if (t.state === 'ok') done('已送到 Bark，请看 iPad 的通知', 'q-good');
              else done('失败：' + (t.error || '未知错误'), 'q-bad');
              resolve();
            } else if (Date.now() - t0 > 45000) {
              done('45 秒内没有结果，请稍后看「最近一次」', 'q-bad');
              resolve();
            } else poll();
          }, function (e) {
            if (Date.now() - t0 > 45000) { done('失败：' + e.message, 'q-bad'); resolve(); } else poll();
          });
        }, 1000);
      })();
    });
  }, function (e) { done('失败：' + e.message, 'q-bad'); });
}
$('push-save').addEventListener('click', savePushKey);
$('push-key').addEventListener('keydown', function (e) {
  if (e.key === 'Enter' && !e.isComposing) { e.preventDefault(); savePushKey(); }
});
['enabled', 'sms', 'call', 'body'].forEach(function (k) {
  var el = $('push-' + k);
  el.addEventListener('change', function () {
    var p = {};
    p[k] = !!el.checked;
    savePush(p);
  });
});
$('push-test').addEventListener('click', testPush);

// ---------------------------------------------------------------- boot
window.__dj = { S: S, sync: sync, connect: connect, sendMsg: sendMsg, openConv: openConv, switchTab: switchTab, render: render,
  deleteIds: deleteIds, unreadTotal: unreadTotal, missedNew: missedNew, convs: convs,
  P: P, loadPush: loadPush, savePush: savePush, savePushKey: savePushKey, testPush: testPush };
renderSig();
render();
sync();
connect();
loadPush();
})();
