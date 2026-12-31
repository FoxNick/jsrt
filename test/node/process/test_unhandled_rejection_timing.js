const assert = require('jsrt:assert');

// Regression test (caidou / node-json-db false alarms): unhandledRejection
// must follow Node.js checkpoint timing.
//
// Before the fix, the engine's host rejection tracker printed an
// UnhandledPromiseRejectionWarning the moment a promise rejected, even when a
// handler was attached in the same tick ("try { return await f() } catch {}").
// Real-world symptom: every node-json-db getObjectDefault('/missing') call in
// caidou logged "Can't find dataPath" rejections on stderr.
//
// Node semantics verified here:
//   (1) rejection caught in the same tick  -> never reported
//   (2) rejection with no handler          -> reported once, at the checkpoint
//   (3) catch attached in a later tick     -> reported once, then
//                                             'rejectionHandled'
//   (4) node-json-db await+catch pattern   -> silent

const events = [];
process.on('unhandledRejection', (reason) => {
  events.push('unhandled:' + (reason && reason.message));
});
process.on('rejectionHandled', () => {
  events.push('handled');
});

// (1) Same-tick await+catch.
async function caughtSameTick() {
  try {
    return await Promise.reject(new Error('same-tick'));
  } catch (e) {
    assert.strictEqual(e.message, 'same-tick');
    events.push('caught:same-tick');
  }
}

// (2) Genuinely unhandled: no handler ever.
const unhandledPromise = Promise.reject(new Error('never-caught'));

// (3) Catch attached in a later macrotask.
const latePromise = Promise.reject(new Error('late-caught'));
setTimeout(() => latePromise.catch(() => events.push('caught:late')), 5);

// (4) node-json-db style: throwing helper awaited inside try/catch.
// A dedicated listener records everything it sees; the assertion later only
// forbids jsondb's own dataPath error from appearing (other test promises
// legitimately report).
const jsonDbEvents = [];
process.on('unhandledRejection', (reason) => {
  jsonDbEvents.push(reason && reason.message);
});
async function getData(path) {
  if (path === '/missing')
    throw new Error("Can't find dataPath: " + path + '. Stopped at x');
  return {};
}

(async () => {
  let v;
  try {
    v = await getData('/missing');
  } catch (e) {
    v = 'DEFAULT';
  }
  assert.strictEqual(v, 'DEFAULT', 'getObjectDefault fallback must work');
})();

caughtSameTick().then(() => {
  // Let checkpoints run and the late catch fire, then assert.
  setTimeout(() => {
    assert.ok(
      events.includes('caught:same-tick'),
      'same-tick catch must run'
    );
    assert.ok(
      !events.includes('unhandled:same-tick'),
      'same-tick caught rejection must NOT report unhandledRejection'
    );
    assert.ok(
      events.includes('unhandled:never-caught'),
      'genuinely unhandled rejection must report'
    );
    assert.strictEqual(
      events.filter((e) => e === 'unhandled:late-caught').length,
      1,
      'late-caught rejection must report exactly once before its catch'
    );
    assert.ok(events.includes('caught:late'), 'late catch must run');
    assert.ok(
      events.includes('handled'),
      'late catch must emit rejectionHandled'
    );
    assert.strictEqual(
      jsonDbEvents.filter((m) => m && m.indexOf('dataPath') >= 0).length,
      0,
      'jsondb same-tick await+catch must never report a dataPath rejection'
    );
    assert.strictEqual(
      events.filter((e) => e.startsWith('unhandled:')).length,
      2,
      'exactly two rejections may report (never-caught, late-caught)'
    );
    console.log('PASS unhandledRejection checkpoint timing');
  }, 30);
});
