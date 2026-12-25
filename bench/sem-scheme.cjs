// is_special_scheme / is_valid_scheme 语义等价验证（含大小写、冒号、非法字符）
const assert = require('node:assert');
const path = require('node:path');
let pass = 0, fail = 0;
function t(name, fn) { try { fn(); pass++; } catch (e) { fail++; console.log('FAIL ' + name + ': ' + e.message); } }
// is_special_scheme 通过 URL 行为间接验证
const specials = ['http:', 'https:', 'ws:', 'wss:', 'file:', 'ftp:'];
const nonSpecials = ['sc:', 'custom:', 'htt:', 'httpsx:', 'wsx:', 'f:', 'ftp2:'];
for (const s of specials) {
  t('special ' + s, () => { const u = new URL(s + '//a.b/x'); assert.ok(u.hostname === 'a.b' || u.protocol === s); });
}
for (const s of nonSpecials) {
  t('non-special ' + s, () => { const u = new URL(s + '//a.b/x'); assert.strictEqual(u.protocol, s); });
}
// 大小写混合（is_special_scheme 必须大小写不敏感）
for (const s of ['HTTP:', 'Https:', 'Ws:', 'WSS:', 'FILE:', 'Ftp:', 'HtTpS:']) {
  t('case ' + s, () => { const u = new URL(s + '//a.b/x'); assert.strictEqual(u.protocol, s.toLowerCase()); });
}
// is_valid_scheme 非法字符（WHATWG：scheme 解析前移除全部 ASCII tab/LF/CR，
// 故 ht\ttp:/ht\n: 是合法 scheme，空格/\v/\f 保留在 scheme 内才非法）
for (const s of ['ht tp:', 'h;t:', '1http:', 'h_:']) {
  t('invalid scheme ' + JSON.stringify(s), () => assert.throws(() => new URL(s + '//x')));
}
t('tab 空白移除后合法 ht\ttp:', () => { const u = new URL('ht\ttp://x'); assert.strictEqual(u.protocol, 'http:'); });
t('LF 空白移除后合法 ht\n:', () => { const u = new URL('ht\n://x'); assert.strictEqual(u.protocol, 'ht:'); });
// 合法 scheme
for (const s of ['a:', 'a+:', 'a-:', 'a.:', 'a1:', 'AbcDef:', 'z:']) {
  t('valid scheme ' + s, () => { const u = new URL(s + 'x'); assert.strictEqual(u.protocol, s.toLowerCase()); });
}
// file 特殊：空主机名允许
t('file 空主机', () => { const u = new URL('file:///x'); assert.strictEqual(u.hostname, ''); });
// file 大小写
t('file 大写', () => { const u = new URL('FILE:///x'); assert.strictEqual(u.protocol, 'file:'); });
// 尾部只有冒号
for (const s of ['http', 'https', 'ws', 'wss', 'file', 'ftp']) {
  t('scheme 无冒号 ' + s, () => assert.throws(() => new URL(s + 'x')));
}
// URL.search / searchParams 联动（依赖 is_special_scheme 的编码路径）
t('特殊 scheme 编码', () => { const u = new URL('https://a.b/p?q=a b'); assert.ok(u.href.includes('a%20b')); });
t('非特殊 scheme 编码', () => { const u = new URL('sc://a.b/p?q=a b'); assert.ok(u.href.includes('a%20b')); });
// 大量随机 scheme 下行为确定性
const chars = 'abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+-._';
let consistent = true;
for (let i = 0; i < 5000; i++) {
  let s = '';
  for (let j = 0; j < 1 + (i % 6); j++) s += chars[(i * 7 + j * 13) % chars.length];
  s += ':';
  let r1, r2;
  try { r1 = new URL(s + 'x').protocol; } catch (e) { r1 = 'THROW'; }
  try { r2 = new URL(s + 'x').protocol; } catch (e) { r2 = 'THROW'; }
  if (r1 !== r2) consistent = false;
}
t('5000 随机 scheme 结果确定性', () => assert.ok(consistent));
console.log('pass=' + pass + ' fail=' + fail);
process.exit(fail === 0 ? 0 : 1);
