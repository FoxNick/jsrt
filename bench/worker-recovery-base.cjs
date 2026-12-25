const { Worker } = require('node:worker_threads');
function start(script) {
  return new Promise(resolve => {
    const w = new Worker({eval: script});
    const result = {code: null, error: null};
    w.on('error', e => { result.error = e && e.message; });
    w.on('exit', code => { result.code = code; resolve(result); });
  });
}
(async () => {
  const clean = await start("parentPort.postMessage(42)");
  if (clean.code !== 0) throw new Error('clean=' + clean.code);
  const failure = await start("throw new Error('boom')");
  if (failure.code !== 1 || failure.error !== 'Worker script failed') throw new Error('failure=' + JSON.stringify(failure));
  console.log('BASE_OK', JSON.stringify({clean, failure}));
  process.exit(0);
})().catch(e => { console.error(e); process.exit(1); });
