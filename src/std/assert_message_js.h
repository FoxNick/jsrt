#ifndef __JSRT_ASSERT_MESSAGE_JS_H__
#define __JSRT_ASSERT_MESSAGE_JS_H__

/* Node.js AssertionError message generator (embedded JS).
 * Uses the engine's own string handling instead of a C-level value printer.
 * Signature: (kind, actual, expected) -> string
 *   kind === 'strict' : assert.strictEqual message
 *   kind === 'deep'   : assert.deepStrictEqual message (multi-line LCS diff)
 */
static const char JSRT_ASSERT_MESSAGE_JS[] =
  "(function(kind, a, b){\n"
  "  function ident(k){ return /^[A-Za-z_$][A-Za-z0-9_$]*$/.test(k); }\n"
  "  function one(v){\n"
  "    if (typeof v === 'string') return \"'\" + v + \"'\";\n"
  "    if (v === null) return 'null';\n"
  "    if (typeof v === 'undefined') return 'undefined';\n"
  "    if (typeof v === 'number') return Object.is(v, -0) ? '-0' : String(v);\n"
  "    if (Array.isArray(v)) {\n"
  "      if (!v.length) return '[]';\n"
  "      return '[ ' + v.map(one).join(', ') + ' ]';\n"
  "    }\n"
  "    if (typeof v === 'object') {\n"
  "      var ks = Object.keys(v);\n"
  "      if (!ks.length) return '{}';\n"
  "      return '{ ' + ks.map(function(k){ return (ident(k)?k:\"'\"+k+\"'\") + ': ' + one(v[k]); }).join(', ') + ' }';\n"
  "    }\n"
  "    return String(v);\n"
  "  }\n"
  "  if (kind === 'strict') {\n"
  "    return 'Expected values to be strictly equal:\\n\\n' + one(a) + ' !== ' + one(b) + '\\n';\n"
  "  }\n"
  "  // deep: dump both values as multi-line text, then LCS line diff (Node style)\n"
  "  function dump(v, ind){\n"
  "    ind = ind || '';\n"
  "    if (Array.isArray(v)) {\n"
  "      if (!v.length) return '[]';\n"
  "      var it = v.map(function(x){ return dump(x, ind + '  '); });\n"
  "      return '[\\n' + it.map(function(s){ return ind + '  ' + s; }).join(',\\n') + '\\n' + ind + ']';\n"
  "    }\n"
  "    if (v && typeof v === 'object') {\n"
  "      var ks = Object.keys(v);\n"
  "      if (!ks.length) return '{}';\n"
  "      var ps = ks.map(function(k){ return ind + '  ' + (ident(k)?k:\"'\"+k+\"'\") + ': ' + dump(v[k], ind + '  '); });\n"
  "      return '{\\n' + ps.join(',\\n') + '\\n' + ind + '}';\n"
  "    }\n"
  "    return one(v);\n"
  "  }\n"
  "  var A = dump(a, '').split('\\n'), B = dump(b, '').split('\\n');\n"
  "  var n = A.length, m = B.length, dp = [];\n"
  "  for (var i = 0; i <= n; i++) { dp[i] = []; for (var j = 0; j <= m; j++) dp[i][j] = 0; }\n"
  "  for (i = n - 1; i >= 0; i--) for (j = m - 1; j >= 0; j--)\n"
  "    dp[i][j] = A[i] === B[j] ? dp[i+1][j+1] + 1 : Math.max(dp[i+1][j], dp[i][j+1]);\n"
  "  var lines = []; i = 0; j = 0;\n"
  "  while (i < n && j < m) {\n"
  "    if (A[i] === B[j]) { lines.push('  ' + A[i]); i++; j++; }\n"
  "    else if (dp[i+1][j] >= dp[i][j+1]) { lines.push('+ ' + A[i]); i++; }\n"
  "    else { lines.push('- ' + B[j]); j++; }\n"
  "  }\n"
  "  while (i < n) { lines.push('+ ' + A[i]); i++; }\n"
  "  while (j < m) { lines.push('- ' + B[j]); j++; }\n"
  "  return 'Expected values to be strictly deep-equal:\\n+ actual - expected\\n\\n' + lines.join('\\n') + '\\n';\n"
  "})\n"
;

#endif
