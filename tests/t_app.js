const path = require('path');
const a = require(path.join(__dirname, '../web/app.js'));
let fails = 0;
const cases = [
  ['【招商银行】您的验证码为 482916，您尾号 6688 的信用卡正在进行网上支付，请在 5 分钟内完成验证，切勿告知他人。', '482916'],
  ["Your Apple ID Code is: 739204. Don't share it with anyone.", '739204'],
  ['【工商银行】校验码：A7K9Q2，您正在进行网上银行登录，如非本人操作请勿泄露。', 'A7K9Q2'],
  ['【工商银行】校验码：ABC123，您正在登录手机银行，如非本人操作请致电 95588。', 'ABC123'],
  ['订单号 2026121812345 已发货，预计 12 月 20 日送达。', null],
  ['明天 3pm 开会 meeting room B2，记得带 laptop。', null],
  ['【京东】您的取件码为 0583，包裹已到京东快递驿站（3 号楼东侧），请于 18:00 前取件。', '0583'],
  ['G-123456 is your Google verification code.', '123456'],
  ['您的验证码是 1234，5 分钟内有效。', '1234'],
  ['【中国电信】您本月流量已用 28.6GB，余额 56.30 元。验证码相关业务请拨 10000', null],
  ['【某银行】您尾号1234的卡消费 2000元，动态码 556677', '556677'],
  ['test 2', null],
  ['【微信】验证码 8823 用于登录，5分钟内有效。', '8823'],
  ['Use 4721 as your login code for Uber.', '4721'],
  ['您正在登录，验证码 12345678，2026年12月有效', '12345678'],
];
for (const [t, want] of cases) {
  const r = a.findCode(t);
  const got = r ? r.code : null;
  const pass = got === want;
  if (!pass) fails++;
  console.log((pass ? 'PASS' : 'FAIL') + ' code ' + JSON.stringify(got) + ' want ' + JSON.stringify(want) + '  <- ' + t.slice(0, 40));
  if (r && t.slice(r.start, r.end) !== r.code) { fails++; console.log('FAIL offsets'); }
}
const eq = (name, got, want) => { const p = JSON.stringify(got) === JSON.stringify(want); if (!p) fails++; console.log((p ? 'PASS ' : 'FAIL ') + name + ' ' + JSON.stringify(got)); };
eq('pkey +86', a.pkey('+8613800138000'), '13800138000');
eq('pkey bare', a.pkey('13800138000'), '13800138000');
eq('pkey short', a.pkey('95588'), '95588');
eq('fmtNum', a.fmtNum('+8613800138000'), '+86 138 0013 8000');
eq('fmtNum2', a.fmtNum('10086'), '10086');
eq('sign', a.sign('【招商银行】您的'), '招商银行');
eq('sign end', a.sign('xx 回复TD退订【京东】'), '京东');
eq('segs gsm 160', a.segs('a'.repeat(160)).n, 1);
eq('segs gsm 161', a.segs('a'.repeat(161)).n, 2);
eq('segs ucs 70', a.segs('中'.repeat(70)).n, 1);
eq('segs ucs 71', a.segs('中'.repeat(71)).n, 2);
eq('segs emoji chars', a.segs('👍👍').chars, 2);
eq('validNum', [a.validNum('+8613800138000'), a.validNum('12'), a.validNum('1+2'), a.validNum('+'), a.validNum('123')], [true, false, false, false, true]);
eq('normNum', a.normNum('138 0013-8000'), '13800138000');
eq('esc', a.esc('<a href="x">&\''), '&lt;a href=&quot;x&quot;&gt;&amp;&#39;');
// the same cases drive the C port (tests/test_push.c): keeps both in step
const tsv = require('fs').readFileSync(path.join(__dirname, 'code_cases.tsv'), 'utf8').split('\n').filter(Boolean);
let tsvBad = 0;
for (const line of tsv) {
  const [want, text] = line.split('\t');
  const r = a.findCode(text);
  if ((r ? r.code : '-') !== want) { tsvBad++; console.log('FAIL code_cases.tsv ' + (r ? r.code : '-') + ' want ' + want + '  <- ' + text); }
}
eq('code_cases.tsv all match (' + tsv.length + ')', tsvBad, 0);
console.log('fails=' + fails);
process.exit(fails ? 1 : 0);
