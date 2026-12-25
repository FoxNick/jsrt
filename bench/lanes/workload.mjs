#!/usr/bin/env node
/**
 * bench/lanes/workload.mjs - shared measurement workload for the jsrt lanes.
 *
 * Every lane measures the same three groups so a result is comparable across
 * lanes and across builds:
 *   url          - WHATWG URL parsing / serialization (src/url)
 *   node-compat  - Node.js compatibility surface (Buffer, path, events, fs)
 *   startup      - process/runtime bring-up cost
 *
 * Timing uses process.hrtime.bigint() (monotonic, nanosecond). Each group
 * runs a warmup phase that is discarded, then `rounds` measured rounds; the
 * reported value is the median round, which rejects a single noisy round
 * without hiding a systematic regression.
 *
 * Output: one JSON object on stdout (machine readable, the runner seals it).
 */

const GROUPS = ['url', 'node-compat', 'startup'];

function nowNs() {
  return Number(process.hrtime.bigint());
}

function median(values) {
  const sorted = [...values].sort((a, b) => a - b);
  const mid = sorted.length >> 1;
  return sorted.length % 2 ? sorted[mid] : (sorted[mid - 1] + sorted[mid]) / 2;
}

/** Run `fn` for `iters` iterations and return nanoseconds per iteration. */
function measure(fn, iters) {
  const t0 = nowNs();
  for (let i = 0; i < iters; i++) fn(i);
  const t1 = nowNs();
  return (t1 - t0) / iters;
}

/**
 * Take `rounds` measurements of `fn`, dropping the first as warmup.
 * Returns { medianNs, rounds: [...] }.
 */
function measureRounds(fn, iters, rounds) {
  const samples = [];
  for (let r = 0; r < rounds + 1; r++) {
    const ns = measure(fn, iters);
    if (r > 0) samples.push(ns);  // first round is the warmup
  }
  return { medianNs: median(samples), rounds: samples };
}

// ---------------------------------------------------------------------------
// Workloads
// ---------------------------------------------------------------------------

const workloads = {
  url(i) {
    const u = new URL(`https://a.b.example.com/p${i}/q?x=${i}&y=2#frag`);
    return u.href.length + u.pathname.length + u.search.length;
  },

  'url-scheme'(i) {
    const u = new URL(`HTTPS://User:Pass@Example.COM:8443/a/../b/./c?q=1&r=2`);
    return u.hostname.length + u.port.length + u.protocol.length;
  },

  'url-relative'(i) {
    const base = new URL('https://example.com/dir/page');
    return new URL(`../other/${i}?x=1`, base).href.length;
  },

  'url-percent'(i) {
    const u = new URL(`https://a.b.example.com/p%20ath${i}/q?x=%41%42`);
    return u.href.length;
  },

  buffer(i) {
    const b = Buffer.from(`hello world ${i}`);
    return b.length + b.toString('hex').length;
  },

  'buffer-alloc'(i) {
    const b = Buffer.alloc(256, 0x41);
    return b[0] + b.length;
  },

  path(i) {
    const p = require('node:path');
    return p.resolve('/a/b', `../c/${i}`, 'd').length;
  },

  json(i) {
    const obj = { id: i, name: `item-${i}`, tags: ['a', 'b', 'c'], nested: { x: i * 2 } };
    return JSON.stringify(obj).length + JSON.parse(JSON.stringify(obj)).id;
  },

  events(i) {
    const { EventEmitter } = require('node:events');
    const ee = new EventEmitter();
    let n = 0;
    ee.on('x', () => { n++; });
    ee.emit('x', i);
    return n;
  },

  crypto(i) {
    const c = require('node:crypto');
    return c.createHash('sha256').update(`data-${i}`).digest('hex').length;
  },

  startup(i) {
    // Cost of constructing the objects a typical script touches at startup.
    const o = { a: 1, b: 'two', c: [3, 4, 5], d: { e: null } };
    return Object.keys(o).length;
  },
};

const groups = {
  url: ['url', 'url-scheme', 'url-relative', 'url-percent'],
  'node-compat': ['buffer', 'buffer-alloc', 'path', 'json', 'events', 'crypto'],
  startup: ['startup'],
};

function main() {
  // Parameters come from the environment: the jsrt CLI only recognises a
  // fixed set of switches and would otherwise pass the rest to the script
  // as extra positional arguments.
  const env = (name, def) => (process.env[name] !== undefined ? process.env[name] : def);

  const selected = env('JSRT_BENCH_GROUPS', GROUPS.join(',')).split(',').filter(Boolean);
  const rounds = Number(env('JSRT_BENCH_ROUNDS', '5'));
  const iters = Number(env('JSRT_BENCH_ITERS', '20000'));
  const groupIters = Number(env('JSRT_BENCH_GROUP_ITERS', '2000'));

  const result = {
    schema: 'jsrt-bench-lane-v1',
    rounds,
    iters,
    groups: {},
  };

  for (const group of selected) {
    const names = groups[group];
    if (!names) {
      console.error(`unknown group: ${group}`);
      process.exit(2);
    }
    const groupResult = {};
    for (const name of names) {
      const fn = workloads[name];
      // Warm the module cache and JIT paths before measuring.
      for (let i = 0; i < 200; i++) fn(i);
      const m = measureRounds(fn, groupIters, rounds);
      groupResult[name] = {
        medianNs: Number(m.medianNs.toFixed(1)),
        rounds: m.rounds.map((v) => Number(v.toFixed(1))),
      };
    }
    result.groups[group] = groupResult;
  }

  process.stdout.write(JSON.stringify(result, null, 2) + '\n');
}

main();
