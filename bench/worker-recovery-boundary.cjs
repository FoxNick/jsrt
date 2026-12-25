const { Worker } = require('node:worker_threads');
function start(script, terminate) {
  return new Promise(resolve => {
    const w = new Worker({eval: script});
    const result = {code: null, error: null};
    w.on('error', e => { result.error = e && e.message; });
    w.on('exit', code => { result.code = code; resolve(result); });
    if (terminate) w.terminate();
  });
}
(async () => {
  const boom = "throw new Error('boom')";
  for (let i = 0; i < 2; i++) {
    const r = await start(boom, false);
    if (r.code !== 1) throw new Error('budget=' + JSON.stringify(r));
  }
  await new Promise(resolve => setTimeout(resolve, 180));
  let r = await start(boom, false);
  if (r.code !== 1) throw new Error('half open=' + JSON.stringify(r));
  const terminated = await start("while (true) {}", true);
  if (terminated.code !== 0) throw new Error('terminate=' + JSON.stringify(terminated));
  r = await start("parentPort.postMessage('after terminate')", false);
  if (r.code !== 0) throw new Error('after terminate=' + JSON.stringify(r));
  console.log('BOUNDARY_OK', JSON.stringify({halfOpen: true, terminateNotCounted: true}));
  process.exit(0);
})().catch(e => { console.error(e); process.exit(1); });
