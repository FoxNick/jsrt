const wt = require('node:worker_threads');
const { parentPort } = wt;
parentPort.postMessage(JSON.stringify({
  isMainThread: wt.isMainThread,
  threadId: wt.threadId > 0,
  parentPortType: typeof parentPort,
  hasPost: typeof parentPort.postMessage,
  globalMatch: wt.parentPort === parentPort
}));
