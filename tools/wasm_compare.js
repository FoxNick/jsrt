// WebAssembly conformance and performance suite (wasm3).
//
// Self-contained: every module is assembled from bytes below so the same file
// runs on both builds without fixtures. Each check prints one line with a
// stable prefix so the two runs can be diffed.

const WA = globalThis.WebAssembly;
const results = [];
function check(group, name, fn) {
  let status, detail = '';
  try {
    const r = fn();
    if (r === true) { status = 'ok'; }
    else if (r && typeof r === 'object') { status = r.ok ? 'ok' : 'FAIL'; detail = r.detail || ''; }
    else { status = 'FAIL'; detail = 'returned ' + String(r); }
  } catch (e) {
    status = 'THROW';
    detail = (e && e.name ? e.name + ': ' : '') + (e && e.message ? e.message : String(e));
  }
  results.push({ group, name, status, detail });
  console.log(`[${group}] ${status.padEnd(5)} ${name}${detail ? ' — ' + detail : ''}`);
}

// ------------------------------------------------------------- assembler ----
function uleb(n) { const out = []; do { let b = n & 0x7f; n >>>= 7; if (n) b |= 0x80; out.push(b); } while (n); return out; }
function sleb(n) {
  const out = []; let more = true;
  while (more) {
    let b = n & 0x7f; n >>= 7;
    if ((n === 0 && !(b & 0x40)) || (n === -1 && (b & 0x40))) more = false; else b |= 0x80;
    out.push(b);
  }
  return out;
}
function f64bytes(v) { const b = Buffer.alloc(8); b.writeDoubleLE(v); return [...b]; }
function str(s) { const b = [...Buffer.from(s, 'utf8')]; return [...uleb(b.length), ...b]; }
function section(id, payload) { return [id, ...uleb(payload.length), ...payload]; }
function vec(items) { return [...uleb(items.length), ...items.flat()]; }
const T = { i32: 0x7f, i64: 0x7e, f32: 0x7d, f64: 0x7c, funcref: 0x70, externref: 0x6f };
const ft = (params, results) => [0x60, ...uleb(params.length), ...params, ...uleb(results.length), ...results];
// A function body is a vec of local groups, then instructions, then `end`.
const locals = (n, type) => [1, ...uleb(n), type];
// A local group is (count, type); the body prefixes the group count itself.
const lg = (n, type) => [...uleb(n), type];
const body = (localGroups, ...instrs) => {
  const b = [...uleb(localGroups.length), ...localGroups.flat(), ...instrs, 0x0b];
  return [...uleb(b.length), ...b];
};
const exp = (name, kind, index) => [...str(name), kind, ...uleb(index)];
const I32 = T.i32, I64 = T.i64, F64 = T.f64;

function mod({ types = [], imports = [], funcs = [], tables = [], mems = [], globals = [], exports = [], start = null, codes = [], datas = [] }) {
  const out = [0, 97, 115, 109, 1, 0, 0, 0];
  if (types.length) out.push(...section(1, vec(types)));
  if (imports.length) out.push(...section(2, vec(imports)));
  if (funcs.length) out.push(...section(3, vec(funcs.map(f => uleb(f)))));
  if (tables.length) out.push(...section(4, vec(tables)));
  if (mems.length) out.push(...section(5, vec(mems)));
  if (globals.length) out.push(...section(6, vec(globals)));
  if (exports.length) out.push(...section(7, vec(exports)));
  if (start !== null) out.push(...section(8, uleb(start)));
  if (codes.length) out.push(...section(10, vec(codes)));
  if (datas.length) out.push(...section(11, vec(datas)));
  return new Uint8Array(out);
}

// add(i32,i32) -> i32
const ADD = mod({
  types: [ft([I32, I32], [I32])],
  funcs: [0],
  exports: [exp('add', 0, 0)],
  codes: [body([], 0x20, 0, 0x20, 1, 0x6a)],
});

// add64(i64,i64) -> i64
const ADD64 = mod({
  types: [ft([I64, I64], [I64])],
  funcs: [0],
  exports: [exp('add64', 0, 0)],
  codes: [body([], 0x20, 0, 0x20, 1, 0x7c)],
});

// fadd(f64,f64) -> f64
const FADD = mod({
  types: [ft([F64, F64], [F64])],
  funcs: [0],
  exports: [exp('fadd', 0, 0)],
  codes: [body([], 0x20, 0, 0x20, 1, 0xa0)],
});

// loop(n) -> i32 : sum += i*i for i in [0,n). params: n=0; locals: sum=1, i=2
const LOOP = mod({
  types: [ft([I32], [I32])],
  funcs: [0],
  exports: [exp('loop', 0, 0)],
  codes: [body([lg(2, I32)],
    0x41, ...sleb(0), 0x21, 1,
    0x41, ...sleb(0), 0x21, 2,
    0x02, 0x40,
      0x03, 0x40,
        0x20, 2, 0x20, 0, 0x4e, 0x0d, 1,
        0x20, 1, 0x20, 2, 0x20, 2, 0x6c, 0x6a, 0x21, 1,
        0x20, 2, 0x41, ...sleb(1), 0x6a, 0x21, 2,
        0x0c, 0,
      0x0b,
    0x0b,
    0x20, 1,
  )],
});

// floop(n) -> f64 : same kernel in f64
const FLOOP = mod({
  types: [ft([I32], [F64])],
  funcs: [0],
  exports: [exp('floop', 0, 0)],
  codes: [body([lg(1, F64), lg(1, I32)],
    0x44, ...f64bytes(0), 0x21, 1,
    0x41, ...sleb(0), 0x21, 2,
    0x02, 0x40,
      0x03, 0x40,
        0x20, 2, 0x20, 0, 0x4e, 0x0d, 1,
        0x20, 1,
        0x20, 2, 0xb7, 0x20, 2, 0xb7, 0xa2, 0xa0,
        0x21, 1,
        0x20, 2, 0x41, ...sleb(1), 0x6a, 0x21, 2,
        0x0c, 0,
      0x0b,
    0x0b,
    0x20, 1,
  )],
});

// load8(p) -> i32, plus exported memory. params: p=0
const LOAD8 = mod({
  types: [ft([I32], [I32])],
  funcs: [0],
  mems: [[0x00, ...uleb(1)]],
  exports: [exp('load8', 0, 0), exp('mem', 2, 0)],
  codes: [body([], 0x20, 0, 0x2d, 0x00, 0x00)],
});

// sum(p,len) -> i32 : params p=0 len=1; locals sum=2 i=3
const SUM = mod({
  types: [ft([I32, I32], [I32])],
  funcs: [0],
  mems: [[0x00, ...uleb(1)]],
  exports: [exp('sum', 0, 0), exp('mem', 2, 0)],
  codes: [body([lg(2, I32)],
    0x41, ...sleb(0), 0x21, 2,
    0x41, ...sleb(0), 0x21, 3,
    0x02, 0x40,
      0x03, 0x40,
        0x20, 3, 0x20, 1, 0x4e, 0x0d, 1,
        0x20, 2, 0x20, 0, 0x20, 3, 0x6a, 0x2d, 0x00, 0x00, 0x6a, 0x21, 2,
        0x20, 3, 0x41, ...sleb(1), 0x6a, 0x21, 3,
        0x0c, 0,
      0x0b,
    0x0b,
    0x20, 2,
  )],
});

// env.cb(i32) -> i32 imported; call(x) -> cb(x)
const IMPORT = mod({
  types: [ft([I32], [I32])],
  imports: [[...str('env'), ...str('cb'), 0x00, ...uleb(0)]],
  funcs: [0],
  exports: [exp('call', 0, 1)],
  codes: [body([], 0x20, 0, 0x10, 0)],
});

// pair() -> (i32,i32)
const MULTI = mod({
  types: [ft([], [I32, I32])],
  funcs: [0],
  exports: [exp('pair', 0, 0)],
  codes: [body([], 0x41, ...sleb(1), 0x41, ...sleb(2))],
});

// grow() -> i32 (memory.grow 1), size() -> i32 (memory.size)
const GROW = mod({
  types: [ft([], [I32])],
  funcs: [0, 0],
  mems: [[0x01, ...uleb(1), ...uleb(4)]],
  exports: [exp('grow', 0, 0), exp('size', 0, 1), exp('mem', 2, 0)],
  codes: [
    body([], 0x41, ...sleb(1), 0x40, 0x00),
    body([], 0x3f, 0x00),
  ],
});

// funcref table + call_indirect(idx). The indirect target type is ()->(), so
// the body only has to push the table element index.
const TABLE = mod({
  types: [ft([I32], []), ft([], [])],
  funcs: [0],
  tables: [[T.funcref, 0x01, ...uleb(2), ...uleb(4)]],
  exports: [exp('tbl', 1, 0), exp('callIndirect', 0, 0)],
  codes: [body([], 0x20, 0, 0x11, ...uleb(1), 0x00)],
});

// imported mutable i32 global g; get() -> g; exports g
const GLOBAL = mod({
  types: [ft([], [I32])],
  imports: [[...str('env'), ...str('g'), 0x03, I32, 0x01]],
  funcs: [0],
  exports: [exp('get', 0, 0), exp('g', 3, 0)],
  codes: [body([], 0x23, 0)],
});

// imports env.mem (memory); load8(p) -> i32; re-exports it as "mem"
const IMPORT_MEM = mod({
  types: [ft([I32], [I32])],
  imports: [[...str('env'), ...str('mem'), 0x02, 0x01, ...uleb(1), ...uleb(4)]],
  funcs: [0],
  exports: [exp('load8', 0, 0), exp('mem', 2, 0)],
  codes: [body([], 0x20, 0, 0x2d, 0x00, 0x00)],
});

// externref table
const EXTREF = mod({
  tables: [[T.externref, 0x00, ...uleb(2)]],
  exports: [exp('tbl', 1, 0)],
});

// trap: unreachable
const TRAP = mod({
  types: [ft([], [])],
  funcs: [0],
  exports: [exp('boom', 0, 0)],
  codes: [body([], 0x00)],
});

// SIMD: v128.const then i32x4.extract_lane 0
const SIMD = mod({
  types: [ft([], [I32])],
  funcs: [0],
  exports: [exp('lane0', 0, 0)],
  codes: [body([],
    0xfd, 0x0c, 1, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0, 4, 0, 0, 0,
    0xfd, 0x1b, 0x00,
  )],
});

// bulk memory: memory.fill(0, 0x5a, 8) then load8(3)
const BULK = mod({
  types: [ft([], [I32])],
  funcs: [0],
  mems: [[0x00, ...uleb(1)]],
  exports: [exp('fill', 0, 0), exp('mem', 2, 0)],
  codes: [body([],
    0x41, ...sleb(0), 0x41, ...sleb(0x5a), 0x41, ...sleb(8),
    0xfc, 0x0b, 0x00,
    0x41, ...sleb(3), 0x2d, 0x00, 0x00,
  )],
});

// ============================================================ FUNCTIONAL ====
console.log('=== FUNCTIONAL ===');

check('basic', 'validate(add)', () => WA.validate(ADD) === true);
check('basic', 'validate(garbage)', () => WA.validate(new Uint8Array([1, 2, 3, 4])) === false);
check('basic', 'validate(empty)', () => WA.validate(new Uint8Array([])) === false);

check('basic', 'Module + Instance + add(2,40)', () => {
  const i = new WA.Instance(new WA.Module(ADD));
  const r = i.exports.add(2, 40);
  return r === 42 ? true : { ok: false, detail: 'got ' + r };
});
check('basic', 'i64 result is BigInt', () => {
  const i = new WA.Instance(new WA.Module(ADD64));
  const r = i.exports.add64(1n, 2n);
  return (typeof r === 'bigint' && r === 3n) ? true : { ok: false, detail: typeof r + ' ' + String(r) };
});
check('basic', 'i64 rejects Number (strict BigInt)', () => {
  const i = new WA.Instance(new WA.Module(ADD64));
  try { i.exports.add64(1, 2); return { ok: false, detail: 'accepted a Number' }; }
  catch (e) { return true; }
});
check('basic', 'f64 round trip', () => {
  const i = new WA.Instance(new WA.Module(FADD));
  const r = i.exports.fadd(1.5, 2.25);
  return r === 3.75 ? true : { ok: false, detail: String(r) };
});
check('basic', 'multi-value returns array', () => {
  const i = new WA.Instance(new WA.Module(MULTI));
  const r = i.exports.pair();
  return (Array.isArray(r) && r[0] === 1 && r[1] === 2) ? true : { ok: false, detail: JSON.stringify(r) };
});
check('basic', 'Module.exports / Module.imports', () => {
  const m = new WA.Module(ADD);
  const e = WA.Module.exports(m), im = WA.Module.imports(m);
  return (e.length === 1 && e[0].name === 'add' && e[0].kind === 'function' && im.length === 0)
    ? true : { ok: false, detail: JSON.stringify([e, im]) };
});
check('basic', 'Module.imports sees the import', () => {
  const m = new WA.Module(IMPORT);
  const im = WA.Module.imports(m);
  return (im.length === 1 && im[0].module === 'env' && im[0].name === 'cb' && im[0].kind === 'function')
    ? true : { ok: false, detail: JSON.stringify(im) };
});
check('basic', 'imported JS function callback', () => {
  const i = new WA.Instance(new WA.Module(IMPORT), { env: { cb: x => x * 3 } });
  const r = i.exports.call(14);
  return r === 42 ? true : { ok: false, detail: String(r) };
});
check('basic', 'import throwing propagates the JS error', () => {
  const i = new WA.Instance(new WA.Module(IMPORT), { env: { cb: () => { throw new RangeError('from js'); } } });
  try { i.exports.call(1); return { ok: false, detail: 'no throw' }; }
  catch (e) { return (e instanceof RangeError && e.message === 'from js') ? true : { ok: false, detail: String(e) }; }
});
check('basic', 'missing import object throws', () => {
  try { new WA.Instance(new WA.Module(IMPORT), {}); return { ok: false, detail: 'no throw' }; }
  catch (e) { return true; }
});
check('basic', 'unreachable traps with RuntimeError', () => {
  const i = new WA.Instance(new WA.Module(TRAP));
  try { i.exports.boom(); return { ok: false, detail: 'no throw' }; }
  catch (e) { return (e && e.name === 'RuntimeError') ? true : { ok: false, detail: (e && e.name) + ': ' + (e && e.message) }; }
});
check('basic', 'SIMD v128 + extract_lane', () => {
  const i = new WA.Instance(new WA.Module(SIMD));
  const r = i.exports.lane0();
  return r === 1 ? true : { ok: false, detail: String(r) };
});
check('basic', 'bulk memory.fill', () => {
  const i = new WA.Instance(new WA.Module(BULK));
  const r = i.exports.fill();
  return r === 0x5a ? true : { ok: false, detail: String(r) };
});
check('basic', 'wasm sum over memory matches JS', () => {
  const i = new WA.Instance(new WA.Module(SUM));
  const u8 = new Uint8Array(i.exports.mem.buffer);
  for (let k = 0; k < 256; k++) u8[k] = k;
  const r = i.exports.sum(0, 256);
  let js = 0;
  for (let k = 0; k < 256; k++) js += k;
  return r === js ? true : { ok: false, detail: `${r} vs ${js}` };
});

// ---- standalone Memory / Global / Table ----
check('memory', 'new Memory({initial:1})', () => {
  const m = new WA.Memory({ initial: 1 });
  return (m.buffer instanceof ArrayBuffer && m.buffer.byteLength === 65536)
    ? true : { ok: false, detail: String(m.buffer && m.buffer.byteLength) };
});
check('memory', 'standalone Memory.grow', () => {
  const m = new WA.Memory({ initial: 1, maximum: 4 });
  const old = m.grow(1);
  return (old === 1 && m.buffer.byteLength === 131072) ? true : { ok: false, detail: old + ' ' + m.buffer.byteLength };
});
check('memory', 'Memory.grow past maximum throws', () => {
  const m = new WA.Memory({ initial: 1, maximum: 2 });
  try { m.grow(5); return { ok: false, detail: 'no throw' }; } catch (e) { return true; }
});
check('memory', 'exported memory is a Memory instance', () => {
  const i = new WA.Instance(new WA.Module(LOAD8));
  return (i.exports.mem instanceof WA.Memory) ? true : { ok: false, detail: Object.prototype.toString.call(i.exports.mem) };
});
check('memory', 'wasm memory.grow reflects in buffer', () => {
  const i = new WA.Instance(new WA.Module(GROW));
  const before = i.exports.mem.buffer.byteLength;
  const old = i.exports.grow();
  const after = i.exports.mem.buffer.byteLength;
  return (old === 1 && after === before + 65536) ? true : { ok: false, detail: `${old} ${before}->${after}` };
});
check('memory', 'JS write is visible to wasm', () => {
  const i = new WA.Instance(new WA.Module(LOAD8));
  new Uint8Array(i.exports.mem.buffer)[5] = 0x7b;
  const r = i.exports.load8(5);
  return r === 0x7b ? true : { ok: false, detail: String(r) };
});

check('global', 'new Global + value get/set', () => {
  const g = new WA.Global({ value: 'i32', mutable: true }, 7);
  if (g.value !== 7) return { ok: false, detail: 'initial ' + g.value };
  g.value = 9;
  return g.value === 9 ? true : { ok: false, detail: 'after set ' + g.value };
});
check('global', 'immutable global set throws', () => {
  const g = new WA.Global({ value: 'i32', mutable: false }, 1);
  try { g.value = 2; return { ok: false, detail: 'no throw' }; } catch (e) { return true; }
});
check('global', 'imported mutable global is shared', () => {
  const g = new WA.Global({ value: 'i32', mutable: true }, 5);
  const i = new WA.Instance(new WA.Module(GLOBAL), { env: { g } });
  const first = i.exports.get();
  g.value = 11;
  const second = i.exports.get();
  return (first === 5 && second === 11) ? true : { ok: false, detail: `${first} then ${second}` };
});
check('global', 'i64 global stays BigInt', () => {
  const g = new WA.Global({ value: 'i64', mutable: true }, 1n);
  return (typeof g.value === 'bigint' && g.value === 1n) ? true : { ok: false, detail: typeof g.value };
});

check('table', 'new Table({element:funcref})', () => {
  const t = new WA.Table({ element: 'funcref', initial: 2, maximum: 4 });
  return (t.length === 2 && t.get(0) === null) ? true : { ok: false, detail: t.length + ' ' + String(t.get(0)) };
});
check('table', 'new Table({element:externref})', () => {
  const t = new WA.Table({ element: 'externref', initial: 2, maximum: 3 });
  return t.length === 2 ? true : { ok: false, detail: String(t.length) };
});
check('table', 'standalone Table.grow', () => {
  const t = new WA.Table({ element: 'funcref', initial: 1, maximum: 8 });
  const old = t.grow(2);
  return (old === 1 && t.length === 3) ? true : { ok: false, detail: old + ' ' + t.length };
});
check('table', 'exported table from module', () => {
  const i = new WA.Instance(new WA.Module(TABLE));
  const t = i.exports.tbl;
  return (t instanceof WA.Table && t.length === 2) ? true : { ok: false, detail: Object.prototype.toString.call(t) + ' len=' + (t && t.length) };
});
check('table', 'call_indirect on a null slot traps', () => {
  const i = new WA.Instance(new WA.Module(TABLE));
  try { i.exports.callIndirect(0); return { ok: false, detail: 'no throw' }; }
  catch (e) { return true; }
});
check('table', 'externref round trip through table', () => {
  const i = new WA.Instance(new WA.Module(EXTREF));
  const t = i.exports.tbl;
  const o = { marker: 1 };
  t.set(0, o);
  return t.get(0) === o ? true : { ok: false, detail: String(t.get(0)) };
});

// ============================================================ PERFORMANCE ====
console.log('=== PERFORMANCE ===');
function time(label, fn, iters) {
  const t0 = process.hrtime.bigint();
  for (let k = 0; k < iters; k++) fn();
  const t1 = process.hrtime.bigint();
  const ms = Number(t1 - t0) / 1e6;
  console.log(`[perf] ${label.padEnd(32)} ${ms.toFixed(2).padStart(9)} ms  ${(ms / iters * 1000).toFixed(3)} us/iter`);
  return ms;
}

const iAdd = new WA.Instance(new WA.Module(ADD));
const iAdd64 = new WA.Instance(new WA.Module(ADD64));
const iFadd = new WA.Instance(new WA.Module(FADD));
const iLoop = new WA.Instance(new WA.Module(LOOP));
const iFloop = new WA.Instance(new WA.Module(FLOOP));
const iSum = new WA.Instance(new WA.Module(SUM));
const iBulk = new WA.Instance(new WA.Module(BULK));
let cbCount = 0;
const iImp = new WA.Instance(new WA.Module(IMPORT), { env: { cb: x => { cbCount++; return x + 1; } } });

for (let k = 0; k < 3000; k++) { iAdd.exports.add(k, 1); iLoop.exports.loop(100); iFloop.exports.floop(100); }

const perf = {};
perf.call_i32 = time('call i32 add', () => iAdd.exports.add(1, 2), 2000000);
perf.call_i64 = time('call i64 add (BigInt)', () => iAdd64.exports.add64(1n, 2n), 300000);
perf.call_f64 = time('call f64 add', () => iFadd.exports.fadd(1.5, 2.5), 2000000);
perf.loop_int_1e6 = time('wasm int loop n=1e6', () => iLoop.exports.loop(1000000), 5);
perf.loop_f64_1e6 = time('wasm f64 loop n=1e6', () => iFloop.exports.floop(1000000), 5);
perf.mem_sum_64k = time('wasm byte sum 64KiB', () => iSum.exports.sum(0, 65536), 200);
perf.import_call = time('wasm->JS import call', () => iImp.exports.call(1), 300000);
perf.bulk_fill = time('wasm memory.fill 8B', () => iBulk.exports.fill(), 200000);

{
  const m = new WA.Module(ADD);
  const t0 = process.hrtime.bigint();
  for (let k = 0; k < 200; k++) new WA.Module(ADD);
  const t1 = process.hrtime.bigint();
  perf.compile = Number(t1 - t0) / 1e6;
  console.log(`[perf] ${'compile (200x)'.padEnd(32)} ${perf.compile.toFixed(2).padStart(9)} ms  ${(perf.compile / 200 * 1000).toFixed(1)} us each`);

  const t2 = process.hrtime.bigint();
  for (let k = 0; k < 200; k++) new WA.Instance(m);
  const t3 = process.hrtime.bigint();
  perf.instantiate = Number(t3 - t2) / 1e6;
  console.log(`[perf] ${'instantiate (200x)'.padEnd(32)} ${perf.instantiate.toFixed(2).padStart(9)} ms  ${(perf.instantiate / 200 * 1000).toFixed(1)} us each`);
}

function jsLoop(n) { let s = 0; for (let i = 0; i < n; i++) s = (s + i * i) | 0; return s; }
perf.js_ref_loop = time('JS reference int loop n=1e6', () => jsLoop(1000000), 5);

// ============================================================= STABILITY ====
console.log('=== STABILITY ===');

check('stability', '2000x compile+instantiate', () => {
  let last;
  for (let k = 0; k < 2000; k++) last = new WA.Instance(new WA.Module(ADD));
  const r = last.exports.add(1, 1);
  return r === 2 ? true : { ok: false, detail: 'last instance returned ' + r };
});
check('stability', 'many instances dropped, new one still works', () => {
  for (let k = 0; k < 300; k++) { const i = new WA.Instance(new WA.Module(BULK)); i.exports.fill(); }
  const i = new WA.Instance(new WA.Module(BULK));
  const r = i.exports.fill();
  return r === 0x5a ? true : { ok: false, detail: String(r) };
});
check('stability', 'import re-enters the same instance recursively', () => {
  let depth = 0, inst = null;
  inst = new WA.Instance(new WA.Module(IMPORT), { env: { cb: x => {
    depth++;
    if (depth >= 20) return x;
    return inst.exports.call(x + 1);
  } } });
  const r = inst.exports.call(0);
  return (depth === 20 && r === 19) ? true : { ok: false, detail: `depth=${depth} r=${r}` };
});
check('stability', 'instantiate a new module inside an import callback', () => {
  let depth = 0;
  const inner = new WA.Module(ADD);
  const inst = new WA.Instance(new WA.Module(IMPORT), { env: { cb: x => {
    depth++;
    return new WA.Instance(inner).exports.add(x, 1);
  } } });
  let last = 0;
  for (let k = 0; k < 10; k++) last = inst.exports.call(k);
  return (depth === 10 && last === 10) ? true : { ok: false, detail: `depth=${depth} last=${last}` };
});
check('stability', 'instance usable after import threw', () => {
  let throwNow = true;
  const i = new WA.Instance(new WA.Module(IMPORT), { env: { cb: x => { if (throwNow) throw new Error('boom'); return x + 1; } } });
  try { i.exports.call(1); } catch (e) { /* expected */ }
  throwNow = false;
  const r = i.exports.call(1);
  return r === 2 ? true : { ok: false, detail: String(r) };
});
check('stability', 'wasm memory.grow up to the declared maximum', () => {
  const i = new WA.Instance(new WA.Module(GROW));
  let grew = 0, refused = 0;
  for (let k = 0; k < 10; k++) {
    const r = i.exports.grow();
    if (r === -1) refused++; else grew++;
  }
  return (grew === 3 && refused >= 1) ? true : { ok: false, detail: `grew=${grew} refused=${refused}` };
});
check('stability', 'old buffer detached after grow', () => {
  const i = new WA.Instance(new WA.Module(GROW));
  const b0 = i.exports.mem.buffer;
  i.exports.grow();
  const detached = b0.byteLength === 0;
  const b1 = i.exports.mem.buffer;
  return (detached && b1.byteLength > 0) ? true : { ok: false, detail: `detached=${detached} new=${b1.byteLength}` };
});
check('stability', 'table grow then set/get at the new end', () => {
  const t = new WA.Table({ element: 'externref', initial: 1, maximum: 16 });
  t.grow(15);
  const o = {};
  t.set(15, o);
  return (t.length === 16 && t.get(15) === o) ? true : { ok: false, detail: t.length + ' ' + String(t.get(15)) };
});
check('stability', 'out-of-bounds table index throws', () => {
  const t = new WA.Table({ element: 'funcref', initial: 1 });
  try { t.get(99); return { ok: false, detail: 'no throw' }; } catch (e) { return true; }
});
check('stability', 'malformed module -> CompileError', () => {
  try { new WA.Module(new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0, 0x7f])); return { ok: false, detail: 'no throw' }; }
  catch (e) { return (e && e.name === 'CompileError') ? true : { ok: false, detail: (e && e.name) + ': ' + (e && e.message) }; }
});
check('stability', 'wrong import type throws', () => {
  try { new WA.Instance(new WA.Module(IMPORT), { env: { cb: 42 } }); return { ok: false, detail: 'no throw' }; }
  catch (e) { return true; }
});
check('stability', 'two instances have independent memories', () => {
  const m = new WA.Module(BULK);
  const a = new WA.Instance(m), b = new WA.Instance(m);
  new Uint8Array(a.exports.mem.buffer)[0] = 1;
  new Uint8Array(b.exports.mem.buffer)[0] = 2;
  return (new Uint8Array(a.exports.mem.buffer)[0] === 1 &&
          new Uint8Array(b.exports.mem.buffer)[0] === 2)
    ? true : { ok: false, detail: 'memories aliased' };
});
check('stability', 'shared imported Memory across two instances', () => {
  const mem = new WA.Memory({ initial: 1, maximum: 4 });
  const m = new WA.Module(IMPORT_MEM);
  const a = new WA.Instance(m, { env: { mem } });
  const b = new WA.Instance(m, { env: { mem } });
  new Uint8Array(mem.buffer)[7] = 0x2a;
  const ra = a.exports.load8(7), rb = b.exports.load8(7);
  return (ra === 0x2a && rb === 0x2a) ? true : { ok: false, detail: `${ra} ${rb}` };
});
check('stability', 'imported Memory grows for both instances', () => {
  const mem = new WA.Memory({ initial: 1, maximum: 4 });
  const m = new WA.Module(IMPORT_MEM);
  const a = new WA.Instance(m, { env: { mem } });
  const b = new WA.Instance(m, { env: { mem } });
  mem.grow(1);
  const la = a.exports.mem.buffer.byteLength, lb = b.exports.mem.buffer.byteLength;
  return (la === 131072 && lb === 131072) ? true : { ok: false, detail: `${la} ${lb}` };
});
check('stability', 'exported table from an imported table stays in sync', () => {
  const i = new WA.Instance(new WA.Module(EXTREF));
  const t = i.exports.tbl;
  const o1 = { a: 1 }, o2 = { b: 2 };
  t.set(0, o1);
  t.set(1, o2);
  return (t.get(0) === o1 && t.get(1) === o2) ? true : { ok: false, detail: 'table lost identity' };
});

// =============================================================== ASYNC ======
console.log('=== ASYNC ===');
const asyncResults = [];
async function checkAsync(group, name, fn) {
  let status = 'ok', detail = '';
  try {
    const r = await fn();
    if (r !== true) { status = 'FAIL'; detail = (r && r.detail) || String(r); }
  } catch (e) {
    status = 'THROW';
    detail = (e && e.name ? e.name + ': ' : '') + (e && e.message ? e.message : String(e));
  }
  asyncResults.push({ group, name, status, detail });
  console.log(`[${group}] ${status.padEnd(5)} ${name}${detail ? ' — ' + detail : ''}`);
}

await checkAsync('async', 'instantiate(bytes) resolves {module,instance}', async () => {
  const r = await WA.instantiate(ADD);
  return (r && r.module instanceof WA.Module && r.instance instanceof WA.Instance &&
          r.instance.exports.add(1, 2) === 3) ? true : { detail: JSON.stringify(Object.keys(r || {})) };
});
await checkAsync('async', 'compile(bytes) resolves a Module', async () => {
  const m = await WA.compile(ADD);
  return m instanceof WA.Module ? true : { detail: String(m) };
});
await checkAsync('async', 'instantiate(module) resolves an Instance', async () => {
  const m = await WA.compile(ADD);
  const i = await WA.instantiate(m);
  return (i instanceof WA.Instance && i.exports.add(2, 3) === 5) ? true : { detail: String(i) };
});
await checkAsync('async', 'compileStreaming rejects a non-Response', async () => {
  try { await WA.compileStreaming(Promise.resolve({})); return { detail: 'no throw' }; }
  catch (e) { return e instanceof TypeError ? true : { detail: (e && e.name) + ': ' + (e && e.message) }; }
});
await checkAsync('async', 'compileStreaming requires application/wasm MIME', async () => {
  const bad = new Response(new Uint8Array(ADD), { headers: { 'content-type': 'text/plain' } });
  try { await WA.compileStreaming(bad); return { detail: 'accepted text/plain' }; }
  catch (e) { return true; }
});
await checkAsync('async', 'compileStreaming accepts application/wasm', async () => {
  const good = new Response(new Uint8Array(ADD), { headers: { 'content-type': 'application/wasm' } });
  const m = await WA.compileStreaming(good);
  return m instanceof WA.Module ? true : { detail: String(m) };
});

// ============================================================== SUMMARY =====
console.log('=== SUMMARY ===');
const all = results.concat(asyncResults);
const byGroup = {};
for (const r of all) {
  byGroup[r.group] = byGroup[r.group] || { ok: 0, notok: 0 };
  if (r.status === 'ok') byGroup[r.group].ok++; else byGroup[r.group].notok++;
}
let totalOk = 0, totalNot = 0;
for (const [g, v] of Object.entries(byGroup)) {
  console.log(`[summary] ${g.padEnd(10)} ok=${String(v.ok).padStart(3)} notok=${String(v.notok).padStart(3)}`);
  totalOk += v.ok; totalNot += v.notok;
}
console.log(`[summary] TOTAL      ok=${totalOk} notok=${totalNot}`);
console.log('[perf-json] ' + JSON.stringify(perf));
