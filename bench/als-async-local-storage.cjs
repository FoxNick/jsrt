// AsyncLocalStorage reference counting / propagation regression.
//
// Historical bug (R51): `run()` passed the borrowed store value to
// JS_SetPropertyStr without duplication (UAF: the object was freed while the
// caller still held it), and `exit()` double-freed the restored store
// (JS_SetPropertyStr consumes the reference). Effects observed before the
// fix: SIGSEGV in promise/timer job teardown for any callback scheduled inside
// `als.run()`, and `getStore()` returning `{}` (freed object) after await.
//
// Run: ./jsrt bench/als-async-local-storage.cjs
const { AsyncLocalStorage } = require('node:async_hooks');

let failures = 0;
function check(name, actual, expected) {
  const a = JSON.stringify(actual);
  const e = JSON.stringify(expected);
  if (a === e) {
    console.log(`OK  ${name}: ${a}`);
  } else {
    failures++;
    console.log(`FAIL ${name}: got ${a}, want ${e}`);
  }
}

async function main() {
  const als = new AsyncLocalStorage();

  // 1. sync-only run
  check('sync-only', als.run({ id: 1 }, () => als.getStore()), { id: 1 });

  // 2. engine snapshot semantics (capsid ALS-ISO-01 / Node.js): the store is
  // only visible while the run() callback executes; the engine slot is
  // restored afterwards.
  const storeObj = { id: 2 };
  als.run(storeObj, () => {});
  check('store-after-run', als.getStore(), undefined);

  // 3. microtask scheduled inside run keeps the store reachable
  const results = [];
  await new Promise(resolve => {
    als.run({ id: 3 }, () => {
      Promise.resolve().then(() => {
        results.push(als.getStore());
        resolve();
      });
    });
  });
  check('microtask-store', results, [{ id: 3 }]);

  // 4. timer callback scheduled inside run
  const timerResults = [];
  await new Promise(resolve => {
    als.run({ id: 4 }, () => {
      setTimeout(() => {
        timerResults.push(als.getStore());
        resolve();
      }, 1);
    });
  });
  check('timer-store', timerResults, [{ id: 4 }]);

  // 5. store propagates across await chains
  async function inner() {
    await new Promise(r => setTimeout(r, 1));
    return als.getStore();
  }
  const afterAwait = await als.run({ id: 5 }, async () => await inner());
  check('await-store', afterAwait, { id: 5 });

  // 6. exit() clears the store during the callback and restores after
  const exitResults = [];
  als.run({ id: 6 }, () => {
    als.exit(() => {
      exitResults.push(['exit-inner', als.getStore()]);
    });
    exitResults.push(['exit-outer', als.getStore()]);
  });
  check('exit-clear-restore', exitResults, [['exit-inner', undefined], ['exit-outer', { id: 6 }]]);

  // 7. exit() does not corrupt the store afterwards (double-free check)
  als.run({ id: 7 }, () => {
    als.exit(() => {});
    check('exit-then-store', als.getStore(), { id: 7 });
  });

  console.log(`pass=${7 - failures} fail=${failures}`);
  process.exitCode = failures === 0 ? 0 : 1;
}

main().catch(err => {
  console.error('UNHANDLED', err);
  process.exitCode = 1;
});
