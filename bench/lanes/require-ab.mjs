// A/B workload: first-require cost of the heavy builtin modules.
// Prints one line so the interleaved runner can capture it.
const parts = [];
function t(fn) {
  const a = process.hrtime.bigint();
  fn();
  const b = process.hrtime.bigint();
  return Number(b - a) / 1000; // microseconds
}
parts.push('path=' + t(() => require('node:path')).toFixed(0));
parts.push('fs=' + t(() => require('node:fs')).toFixed(0));
parts.push('events=' + t(() => require('node:events')).toFixed(0));
parts.push('crypto=' + t(() => require('node:crypto')).toFixed(0));
parts.push('os=' + t(() => require('node:os')).toFixed(0));
parts.push('util=' + t(() => require('node:util')).toFixed(0));
console.log(parts.join(' '));
