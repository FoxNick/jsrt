const assert = require('node:assert');
// 1. node:test 基本面
const { test, describe, it, before, after, beforeEach, afterEach, run } = require('node:test');
assert.strictEqual(typeof test, 'function');
assert.strictEqual(typeof describe, 'function');
assert.strictEqual(typeof it, 'function');
let hookLog = [];
let asyncRan = false;
describe('suite1', () => {
  before(() => hookLog.push('before'));
  after(() => hookLog.push('after'));
  beforeEach(() => hookLog.push('each'));
  afterEach(() => hookLog.push('eachEnd'));
  test('sync pass', () => { assert.ok(true); });
  test('async pass', async () => { await Promise.resolve(); asyncRan = true; });
  test.skip('skipped', () => { throw new Error('should not run'); });
});
test('top-level', () => { assert.strictEqual(1 + 1, 2); });
// run() 返回摘要
run().then((s) => {
  assert.strictEqual(s.total, 4);
  assert.strictEqual(s.pass, 3);
  assert.strictEqual(s.skip, 1);
  assert.strictEqual(s.fail, 0);
  assert.deepStrictEqual(hookLog, ['before', 'each', 'eachEnd', 'each', 'eachEnd', 'after']);
  assert.ok(asyncRan);
  // 2. 别名模块
  const wc = require('node:webcrypto');
  assert.strictEqual(typeof wc.subtle, 'object');
  const B = require('node:blob');
  assert.strictEqual(typeof B, 'function');
  console.log('R55_VERIFY_OK');
  process.exit(0);
}).catch((e) => { console.error('VERIFY_FAIL', e.message); process.exit(1); });
