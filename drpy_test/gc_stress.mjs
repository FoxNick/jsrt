// 纯 QuickJS GC 压力：不涉及 drpy，验证 qjs_final 引擎在 jsrt 下的堆稳定性
let acc = 0;
for (let i = 0; i < 20000; i++) {
  const arr = [];
  for (let j = 0; j < 50; j++) arr.push({i, j, s: 'x'.repeat(20)});
  const s = JSON.stringify(arr);
  acc += s.length;
  if (i % 5000 === 0 && typeof gc === 'function') gc();
}
console.log('gc stress ok, acc=', acc);
