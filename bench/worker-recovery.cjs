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
  const boom = "throw new Error('boom')";
  for (let i = 0; i < 3; i++) {
    const result = await start(boom);
    if (result.code !== 1) throw new Error('failure=' + JSON.stringify(result));
  }
  const t0 = Date.now();
  await start(boom);
  const elapsed = Date.now() - t0;
  if (elapsed < 80) throw new Error('backoff absent: ' + elapsed);
  const fifth = await start(boom);
  if (fifth.code !== 1) throw new Error('fifth=' + JSON.stringify(fifth));
  const refused = await start(boom);
  if (refused.code !== 2 || refused.error !== 'Worker recovery circuit is open') throw new Error('circuit=' + JSON.stringify(refused));
  const independent = await start("parentPort.postMessage('ok')");
  if (independent.code !== 0) throw new Error('independent=' + independent.code);
  console.log('RECOVERY_OK', JSON.stringify({elapsed, refused, independent}));
  process.exit(0);
})().catch(e => { console.error(e); process.exit(1); });
