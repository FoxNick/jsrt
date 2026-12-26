// worker_threads 模块面回归：worker 内 require('node:worker_threads') 必须返回线程正确值
// （R53 修复前：模块硬编码 isMainThread=true / parentPort=null / threadId=0，
//  导致 Node 惯用的解构写法 const { parentPort } = require('node:worker_threads') 在 worker 内崩溃）
const { Worker } = require('node:worker_threads');
const assert = require('node:assert');
const path = require('node:path');

const workerSrc = `
const wt = require('node:worker_threads');
const { parentPort } = wt;
parentPort.postMessage(JSON.stringify({
  isMainThread: wt.isMainThread,
  threadId: wt.threadId > 0,
  parentPortType: typeof parentPort,
  hasPost: typeof parentPort.postMessage,
  globalMatch: wt.parentPort === parentPort
}));
`;

(async () => {
  // eval 模式
  const w = new Worker({ eval: workerSrc });
  const msg = await new Promise((resolve, reject) => {
    w.on('message', resolve);
    w.on('error', reject);
    setTimeout(() => reject(new Error('timeout')), 3000);
  });
  const m = JSON.parse(msg);
  assert.strictEqual(m.isMainThread, false);
  assert.strictEqual(m.threadId, true);
  assert.strictEqual(m.parentPortType, 'object');
  assert.strictEqual(m.hasPost, 'function');
  assert.strictEqual(m.globalMatch, true);
  await w.terminate();

  // {filename} 对象形式：路径必须作为文件读取（R53 修复前被当作 eval 源码）
  const w2 = new Worker({ filename: path.join(__dirname, 'worker-module-surface-child.cjs') });
  const msg2 = await new Promise((resolve, reject) => {
    w2.on('message', resolve);
    w2.on('error', reject);
    setTimeout(() => reject(new Error('timeout')), 3000);
  });
  assert.strictEqual(JSON.parse(msg2).isMainThread, false);
  await w2.terminate();

  // 主线程模块值不变
  const wtMain = require('node:worker_threads');
  assert.strictEqual(wtMain.isMainThread, true);
  assert.strictEqual(wtMain.parentPort, null);

  console.log('WORKER_MODULE_SURFACE_OK');
  process.exit(0);
})().catch(e => { console.error('FAIL', e.message); process.exit(1); });
