// R52b: AsyncLocalStorage enterWith/disable/bind/snapshot semantics.
const { AsyncLocalStorage } = require('node:async_hooks');
let failures = 0;
function check(name, actual, expected) {
  const a = JSON.stringify(actual), e = JSON.stringify(expected);
  if (a === e) console.log(`OK  ${name}: ${a}`);
  else { failures++; console.log(`FAIL ${name}: got ${a}, want ${e}`); }
}

async function main() {
  const als = new AsyncLocalStorage();

  // 1. enterWith installs the store for subsequent async execution
  als.enterWith({ k: 'enterWith' });
  await new Promise(r => setTimeout(r, 1));
  const afterEnterWith = als.getStore();
  check('enterWith-visible', afterEnterWith, { k: 'enterWith' });
  als.disable();
  await new Promise(r => setTimeout(r, 1));
  check('disable-removed', als.getStore(), undefined);

  // 2. enterWith returns the AsyncLocalStorage instance (chainable)
  const r1 = als.enterWith({ a: 1 });
  check('enterWith-returns-self', r1 === als, true);
  als.disable();

  // 3. disable returns the AsyncLocalStorage instance
  als.enterWith({ b: 2 });
  const r2 = als.disable();
  check('disable-returns-self', r2 === als, true);
  await new Promise(r => setTimeout(r, 1));
  check('disable-async-gone', als.getStore(), undefined);

  // 4. bind(): static method, runs fn under the bind-time snapshot
  const bound = AsyncLocalStorage.bind((x) => [x, als.getStore()]);
  als.run({ bind: true }, () => {});
  // bind captured at creation: store undefined in that snapshot
  const bindResult = bound('arg');
  check('bind-runs-under-captured-snapshot', bindResult, ['arg', undefined]);

  // 5. bind outside run, fn sees its captured snapshot after run exits
  als.enterWith({ afterBind: 1 });
  const bound2 = AsyncLocalStorage.bind(() => als.getStore());
  check('bind-captured-after-enterWith', bound2(), { afterBind: 1 });
  als.disable();

  // 6. snapshot(): static method, runs fn under the snapshot at creation
  // (snapshot() must be called while the snapshot is active, so it captures it)
  let snapFn;
  als.run({ snap: true }, () => {
    snapFn = AsyncLocalStorage.snapshot(() => als.getStore());
  });
  check('snapshot-runs-under-captured-snapshot', snapFn(() => als.getStore()), { snap: true });

  // 7. bind with args propagation and snapshot restore (bind inside run)
  let bound3;
  als.run({ outer: 1 }, () => {
    bound3 = AsyncLocalStorage.bind((a, b) => a + b + (als.getStore() || {}).outer);
  });
  const v = bound3(10, 20);
  check('bind-args-and-restore', v, 31);
  // 7b. bind outside run captures the empty snapshot (Node semantics)
  const bound4 = AsyncLocalStorage.bind((a) => a + (als.getStore() || 0));
  check('bind-outside-run-empty-snapshot', bound4(100), 100);

  // 8. enterWith then run: run shadows enterWith during its callback only
  als.enterWith({ ew: 'base' });
  const seen = [];
  await als.run({ run: 'shadow' }, async () => {
    seen.push(als.getStore());
    await new Promise(r => setTimeout(r, 1));
    seen.push(als.getStore());
  });
  seen.push(als.getStore());
  als.disable();
  check('enterWith-run-shadow-exit', seen, [{ run: 'shadow' }, { run: 'shadow' }, { ew: 'base' }]);

  console.log(`pass=${8 - failures} fail=${failures}`);
  process.exitCode = failures === 0 ? 0 : 1;
}

main().catch(err => { console.error('UNHANDLED', err); process.exitCode = 1; });
