// P3: WHATWG multi-byte TextDecoder semantics
function eq(actual, expected, label) {
  if (actual !== expected) throw new Error(label + ': got ' + JSON.stringify(actual) + ' expected ' + JSON.stringify(expected));
}
function u8(arr) { return new Uint8Array(arr); }
function throws(fn, name, label) {
  try { fn(); } catch (e) { eq(e.name, name, label); return; }
  throw new Error(label + ': expected ' + name);
}

// GBK / GB18030: 中文 + 欧元 + 4 字节范围
eq(new TextDecoder('gbk').decode(u8([0xD6, 0xD0, 0xCE, 0xC4])), '中文', 'gbk 中文');
eq(new TextDecoder('gb18030').decode(u8([0x80])), '€', 'gb18030 euro');
eq(new TextDecoder('gb18030').decode(u8([0x81, 0x30, 0x81, 0x30])), '\u{0080}', 'gb18030 4-byte low');
eq(new TextDecoder('gb18030').decode(u8([0x90, 0x30, 0x81, 0x30])), '\u{10000}', 'gb18030 4-byte astral');
eq(new TextDecoder('gbk').encoding, 'gbk', 'gbk encoding');
eq(new TextDecoder('gb18030').encoding, 'gb18030', 'gb18030 encoding');

// Big5: 繁體中文 + 组合音标特例 (pointer 1133 = 0x88 0x62)
eq(new TextDecoder('big5').decode(u8([0xC1, 0x63, 0xC5, 0xE9])), '繁體', 'big5');
eq(new TextDecoder('big5').decode(u8([0x88, 0x62])), '\u00CA\u0304', 'big5 combo');

// Shift_JIS / EUC-JP / ISO-2022-JP
eq(new TextDecoder('shift_jis').decode(u8([0x82, 0xA0, 0x82, 0xA2])), 'あい', 'sjis');
eq(new TextDecoder('euc-jp').decode(u8([0xA4, 0xA2, 0xA4, 0xA4])), 'あい', 'euc-jp');
eq(new TextDecoder('euc-jp').decode(u8([0x8E, 0xA1])), '｡', 'euc-jp halfwidth');
eq(new TextDecoder('iso-2022-jp').decode(u8([0x1B, 0x24, 0x42, 0x24, 0x22, 0x1B, 0x28, 0x42])), 'あ', 'iso2022jp');

// EUC-KR
eq(new TextDecoder('euc-kr').decode(u8([0xB0, 0xA1, 0xB3, 0xAA])), '가나', 'euc-kr');
eq(new TextDecoder('x-user-defined').decode(u8([0x41, 0x80])), 'A\uF780', 'x-user-defined');

// Streaming across chunks (GBK two-byte, Big5 two-byte, gb18030 four-byte)
{
  const d = new TextDecoder('gbk');
  const a = d.decode(u8([0xD6]), { stream: true });
  const b = d.decode(u8([0xD0, 0xCE, 0xC4]));
  eq(a + b, '中文', 'gbk stream');
}
{
  const d = new TextDecoder('gb18030');
  const a = d.decode(u8([0x90, 0x30]), { stream: true });
  const b = d.decode(u8([0x81, 0x30]));
  eq(a + b, '\u{10000}', 'gb18030 stream');
}
{
  const d = new TextDecoder('big5');
  eq(d.decode(u8([0xC1]), { stream: true }) + d.decode(u8([0x63])), '繁', 'big5 stream');
}

// BOM handling
eq(new TextDecoder('gbk').decode(u8([0xEF, 0xBB, 0xBF, 0xD6, 0xD0])), '中', 'gbk BOM');
eq(new TextDecoder('gbk', { ignoreBOM: true }).decode(u8([0xEF, 0xBB, 0xBF, 0xD6, 0xD0])), '锘恐\uFFFD', 'gbk ignoreBOM');

// fatal errors and non-fatal replacement
throws(() => new TextDecoder('gbk', { fatal: true }).decode(u8([0xFF])), 'TypeError', 'gbk fatal');
throws(() => new TextDecoder('big5', { fatal: true }).decode(u8([0x81, 0x20])), 'TypeError', 'big5 fatal');
eq(new TextDecoder('gbk').decode(u8([0xFF])), '\uFFFD', 'gbk replacement');
eq(new TextDecoder('big5').decode(u8([0x81, 0x20])), '\uFFFD ', 'big5 prepend');
eq(new TextDecoder('gbk').decode(u8([0xD6])), '\uFFFD', 'gbk incomplete final');

// UTF-8 regression
eq(new TextDecoder('utf-8').decode(u8([0xE4, 0xB8, 0xAD, 0xE6, 0x96, 0x87])), '中文', 'utf-8');
console.log('MULTIBYTE_OK');
