// Temporary benchmark used to compare Android arm64 build variants
// (-O3 alone vs -O3 + ThinLTO). Not part of the test suite.

function bench(name, fn, iterations) {
  // warm-up
  for (let i = 0; i < 3; i++) fn();
  const t0 = Date.now();
  for (let i = 0; i < iterations; i++) fn();
  const t1 = Date.now();
  console.log(name + '\t' + (t1 - t0) + 'ms');
}

// 1. tight numeric loop
bench('numeric-loop', () => {
  let s = 0;
  for (let i = 0; i < 200000; i++) s += (i ^ 0x5f3759df) & 0xffff;
  return s;
}, 20);

// 2. string building + concatenation
bench('string-concat', () => {
  let s = '';
  for (let i = 0; i < 20000; i++) s += 'x';
  return s.length;
}, 20);

// 3. array allocation and element access
bench('array-churn', () => {
  let a = [];
  for (let i = 0; i < 50000; i++) a.push(i * 2);
  let sum = 0;
  for (let i = 0; i < a.length; i++) sum += a[i];
  return sum;
}, 20);

// 4. object property access
bench('object-props', () => {
  const o = { a: 1, b: 2, c: 3, d: 4, e: 5 };
  let s = 0;
  for (let i = 0; i < 100000; i++) s += o.a + o.b + o.c + o.d + o.e;
  return s;
}, 20);

// 5. function call overhead
function noop(x) { return x + 1; }
bench('call-overhead', () => {
  let s = 0;
  for (let i = 0; i < 300000; i++) s = noop(s);
  return s;
}, 20);

// 6. JSON round-trip
bench('json-roundtrip', () => {
  const obj = { id: 1, name: 'test', tags: ['a', 'b', 'c'], nested: { x: 1, y: 2 } };
  for (let i = 0; i < 20000; i++) JSON.parse(JSON.stringify(obj));
}, 20);

// 7. regex matching
bench('regex', () => {
  const re = /(\w+)@(\w+)\.com/;
  let n = 0;
  for (let i = 0; i < 100000; i++) if (re.test('user' + i + '@mail.com')) n++;
  return n;
}, 20);

// 8. Map/Set usage
bench('map-set', () => {
  const m = new Map();
  const st = new Set();
  for (let i = 0; i < 50000; i++) { m.set(i, i * 2); st.add(i); }
  let s = 0;
  for (const v of m.values()) s += v;
  return s + st.size;
}, 20);

// 9. GC pressure
bench('gc-pressure', () => {
  let keep = null;
  for (let i = 0; i < 80000; i++) {
    const o = { i, s: 'x' + i, arr: [i, i + 1, i + 2] };
    if ((i & 1023) === 0) keep = o;
  }
  return keep ? keep.i : 0;
}, 10);

console.log('done');
