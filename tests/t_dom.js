// Minimal DOM stub to run web/app.js under node against a live djagent.
// Usage: node --experimental-eventsource t_dom.js http://127.0.0.1:8088 [wide|narrow]
const fs = require('fs'), vm = require('vm');
const BASE = process.argv[2] || 'http://127.0.0.1:8088';
const WIDE = (process.argv[3] || 'wide') === 'wide';
const els = {};
const HTML = fs.readFileSync(require('path').join(__dirname, '../web/index.html'), 'utf8');
const initHidden = new Set([...HTML.matchAll(/<[^>]*\bid="([^"]+)"[^>]*\shidden[\s>]/g)].map(m => m[1]));
const allIds = new Set([...HTML.matchAll(/\bid="([^"]+)"/g)].map(m => m[1]));
function mk(id, attrs) {
  const handlers = {};
  const cls = new Set();
  const e = {
    id, hidden: initHidden.has(id), textContent: '', innerHTML: '', value: '', disabled: false, attrs: Object.assign({}, attrs || {}),
    scrollHeight: 1000, scrollTop: 0, clientHeight: 500,
    style: { setProperty() {}, cssText: '' },
    classList: { add: c => cls.add(c), remove: c => cls.delete(c), contains: c => cls.has(c),
      toggle: (c, on) => { if (on === undefined) on = !cls.has(c); on ? cls.add(c) : cls.delete(c); return on; }, _set: cls },
    addEventListener: (t, f) => { (handlers[t] = handlers[t] || []).push(f); },
    _fire: (t, ev) => (handlers[t] || []).forEach(f => f(ev)),
    getAttribute: k => e.attrs[k] == null ? null : e.attrs[k], setAttribute: (k, v) => { e.attrs[k] = String(v); },
    focus() {}, select() {}, setSelectionRange() {}, closest: () => null,
  };
  return e;
}
const D = {
  visibilityState: 'visible', title: '',
  getElementById: id => { if (!allIds.has(id)) throw new Error('app.js asked for missing #' + id); return els[id] || (els[id] = mk(id)); },
  querySelectorAll: sel => sel === '.tabs button' ? tabs : [],
  createElement: () => mk('tmp'),
  addEventListener() {}, execCommand: () => false,
  activeElement: null,
};
D.body = mk('body'); D.body.appendChild = () => {}; D.body.removeChild = () => {};
D.documentElement = mk('html');
const tabs = ['sms', 'calls', 'status'].map(t => mk('tab-' + t, { 'data-tab': t }));
const store = new Map();
const win = {
  matchMedia: () => ({ matches: WIDE, addEventListener() {} }),
  addEventListener() {}, isSecureContext: false,
};
const ctx = {
  window: win, document: D, console, setTimeout, clearTimeout, setInterval, clearInterval, Promise, Map, Set, JSON, Date, Math, Array, Object, String, Number, RegExp, Error, isNaN,
  AbortController,
  localStorage: { getItem: k => store.has(k) ? store.get(k) : null, setItem: (k, v) => store.set(k, String(v)) },
  history: { state: null, pushState(s) { this.state = s; }, back() {} },
  location: { reload() {} }, navigator: {},
  confirm: () => true,
  fetch: (p, o) => fetch(BASE + p, o),
  EventSource: class extends EventSource { constructor(p) { super(BASE + p); } },
};
win.visualViewport = undefined;
vm.createContext(ctx);
vm.runInContext(fs.readFileSync(process.argv[4] || require('path').join(__dirname, '../web/app.js'), 'utf8'), ctx, { filename: 'app.js' });
const dj = win.__dj;
const require_pkey = p => { let d = String(p || '').replace(/[^\d]/g, ''); if (d.length === 13 && d.slice(0, 2) === '86') d = d.slice(2); return d || String(p || '?'); };
const sleep = ms => new Promise(r => setTimeout(r, ms));
let fails = 0;
const check = (name, ok, extra) => { if (!ok) fails++; console.log((ok ? 'PASS ' : 'FAIL ') + name + (extra ? '  ' + extra : '')); };
const strip = h => h.replace(/<[^>]+>/g, ' ').replace(/\s+/g, ' ').trim();
if (process.argv[5] === 'reconn') {
  const t0 = Date.now(); let last = '';
  setInterval(() => {
    const S = dj.S;
    const st = S.conn + ' netErr=' + JSON.stringify(S.netErr) + ' uptime=' + (S.status && S.status.uptime_s) + ' title=' + D.title;
    if (st !== last) { console.log(((Date.now() - t0) / 1000).toFixed(1) + 's ' + st); last = st; }
  }, 100);
  setTimeout(() => process.exit(0), +process.argv[6] || 30000);
} else (async () => {
  await sleep(1500);
  const S = dj.S;
  check('initial sync loaded sms', S.msgs.size >= 8, 'msgs=' + S.msgs.size + ' lastSms=' + S.lastSms);
  check('calls loaded', S.calls.size >= 2, 'calls=' + S.calls.size);
  check('status loaded', !!S.status && S.status.modem.operator === '中国电信');
  check('SSE live', S.conn === 'live', S.conn);
  check('first visit marks all read', dj.unreadTotal() === 0, 'unread=' + dj.unreadTotal());
  if (dj.unreadTotal()) { const un = []; S.msgs.forEach(m => { if (m.dir === 'in' && m.id > (S.read[require_pkey(m.peer)] || 0)) un.push(m.id + ':' + m.peer); }); console.log('  read=' + JSON.stringify(S.read) + ' unread=' + un.join(',') + ' cur=' + S.cur + ' tab=' + S.tab); }
  const list = els['list-sms'].innerHTML;
  check('list has 招商银行 name from signature', list.includes('招商银行'));
  const chips = (list.match(/class="chip">([^<]+)</g) || []).map(x => x.slice(13, -1));
  check('list shows code chips for last-message codes', chips.length >= 2, 'chips=' + JSON.stringify(chips));
  check('sig chip', strip(els['sig'].innerHTML).includes('中国电信 LTE'), strip(els['sig'].innerHTML));
  check('status view renders RSRP', strip(els['status-view'].innerHTML).includes('RSRP'), strip(els['status-view'].innerHTML).slice(0, 120));
  // simulate unread: forget read marks for one conversation
  S.read['13800138000'] = 0; dj.render();
  const u = dj.unreadTotal();
  check('unread count after reset', u >= 2, 'unread=' + u + ' title=' + D.title);
  check('title has unread', D.title.startsWith('(' + u + ')'), D.title);
  dj.openConv('13800138000');
  await sleep(100);
  check('opening conversation marks read', dj.unreadTotal() === 0 && !D.title.startsWith('('), 'unread=' + dj.unreadTotal() + ' title=' + D.title);
  const th = els['msgs'].innerHTML;
  check('thread shows bubbles', (th.match(/class="m /g) || []).length >= 4, 'bubbles=' + (th.match(/class="m /g) || []).length);
  check('thread failed out msg has retry', th.includes('data-retry'));
  check('thread header name', els['th-name'].textContent === '+86 138 0013 8000', els['th-name'].textContent);
  dj.openConv('1069055533');
  await sleep(50);
  const th2 = els['msgs'].innerHTML;
  check('code highlighted with mark', th2.includes('<mark>482916</mark>'));
  check('copy button', th2.includes('data-copy="482916"'));
  // copy click via delegated handler; execCommand is false in the stub -> fallback modal
  els['msgs']._fire('click', { target: { closest: s => s === '[data-copy]' ? { getAttribute: () => '482916' } : null } });
  check('copy fallback shows modal when execCommand fails', els['copybox'].hidden === false && els['copybox-input'].value === '482916');
  // send ok
  dj.openConv('13800138000');
  dj.sendMsg('+8613800138000', 'node 测试 👍');
  await sleep(100);
  const loc = S.local[S.local.length - 1];
  check('local bubble while sending', loc && loc.status === 'sending' && els['msgs'].innerHTML.includes('发送中'));
  await sleep(2500);
  const sent = Array.from(S.msgs.values()).find(m => m.body === 'node 测试 👍');
  check('sent message stored + local removed', sent && sent.status === 'sent' && !S.local.some(l => l.body === 'node 测试 👍'), sent && ('id=' + sent.id));
  // send fail
  dj.sendMsg('+8613800138000', 'please fail now');
  await sleep(2500);
  const failed = Array.from(S.msgs.values()).find(m => m.body === 'please fail now');
  check('failed send stored as failed', failed && failed.status === 'failed');
  check('toast shows failure', els['toast'].textContent.includes('发送失败'), els['toast'].textContent);
  // delete both
  await dj.deleteIds([String(sent.id), String(failed.id)]);
  await sleep(300);
  check('delete removed from state', !S.msgs.has(sent.id) && !S.msgs.has(failed.id));
  // push settings (Bark). Run the mock with DJAGENT_CURL=tests/fake_curl.sh so nothing is really sent.
  await dj.loadPush();
  check('push card loaded', !!dj.P.cfg && dj.P.cfg.ok === true, JSON.stringify(dj.P.cfg));
  els['push-key'].value = '  https://api.day.app/AbCdEfGhIjKlMnOpQrSt9z/这里改成你自己的推送内容 ';
  await dj.savePushKey();
  const pc = dj.P.cfg;
  check('push key saved + masked', pc.has_key && pc.key === '****St9z' && pc.enabled && els['push-key'].value === '', JSON.stringify(pc));
  check('push state text', els['push-state'].textContent.includes('已开启') && els['push-state'].textContent.includes('****St9z'), els['push-state'].textContent);
  check('push switches reflect config', ['enabled', 'sms', 'call', 'body'].every(k => els['push-' + k].checked === true));
  els['push-body'].checked = false; els['push-body']._fire('change', {});
  await sleep(300);
  check('push toggle saved', dj.P.cfg.body === false, JSON.stringify(dj.P.cfg));
  els['push-body'].checked = true; els['push-body']._fire('change', {});
  await sleep(300);
  await dj.testPush();
  check('test push result shown', els['push-test-res'].textContent.includes('已送到'), els['push-test-res'].textContent);
  check('last push shown', els['push-last'].textContent.startsWith('成功'), els['push-last'].textContent);
  els['push-key'].value = 'not a key!';
  await dj.savePushKey();
  check('bad push key rejected', els['toast'].textContent.includes('没认出') && dj.P.cfg.key === '****St9z', els['toast'].textContent);
  // wait for live events: sms and call ringing/ended
  const t0 = Date.now(); const n0 = S.msgs.size; let sawRing = false, sawEnd = false, ringText = '';
  while (Date.now() - t0 < 45000 && !(sawEnd && S.msgs.size > n0)) {
    await sleep(250);
    if (!els['callbar'].hidden && !els['callbar'].classList.contains('ended')) { sawRing = true; ringText = els['callbar-text'].textContent; }
    if (sawRing && els['callbar'].classList.contains('ended')) sawEnd = true;
  }
  check('live sms event arrived', S.msgs.size > n0, 'msgs ' + n0 + ' -> ' + S.msgs.size);
  check('ringing banner shown', sawRing, ringText);
  check('banner switches to missed', sawEnd, els['callbar-text'].textContent);
  check('missed badge', !els['badge-calls'].hidden && +els['badge-calls'].textContent >= 1, 'badge=' + els['badge-calls'].textContent);
  dj.switchTab('calls'); dj.render();
  check('calls tab clears missed badge', els['badge-calls'].hidden);
  check('calls list rendered', strip(els['list-calls'].innerHTML).includes('未接来电'), strip(els['list-calls'].innerHTML).slice(0, 80));
  await sleep(1500);   // the push for the last event goes out on the next tick
  const pj = await (await fetch(BASE + '/api/push')).json();
  check('live events were pushed', !!pj.last_ok && pj.queued === 0 && pj.last_error === null, JSON.stringify(pj));
  if (process.env.FAKE_CURL_LOG) {
    const log = fs.readFileSync(process.env.FAKE_CURL_LOG, 'utf8');
    const reqs = log.split('\n').filter(l => l.startsWith('STDIN: ')).map(l => JSON.parse(l.slice(7)));
    check('fake curl got an SMS push', reqs.some(r => r.group === '短信' && r.device_key === 'AbCdEfGhIjKlMnOpQrSt9z' && r.url), reqs.length + ' requests');
    check('fake curl got ringing + missed call', reqs.some(r => r.group === '来电' && r.call === '1') && reqs.some(r => /^未接来电/.test(r.title)),
      JSON.stringify(reqs.filter(r => r.group === '来电').map(r => r.title)));
    check('code SMS carries copy', reqs.filter(r => r.copy).every(r => r.autoCopy === '1' && r.body.includes(r.copy)), JSON.stringify(reqs.filter(r => r.copy).map(r => r.copy)));
  }
  console.log('fails=' + fails);
  process.exit(fails ? 1 : 0);
})().catch(e => { console.error('ERROR', e); process.exit(2); });
