#ifndef __JSRT_NODE_INSPECT_JS_H__
#define __JSRT_NODE_INSPECT_JS_H__

/* Node.js util.inspect compact formatter (embedded JS).
 * Supports the commonly used options: depth, maxArrayLength.
 * Signature: (value[, options]) -> string  */
static const char JSRT_INSPECT_JS[] =
  "(function(v, opts){\n"
  "  opts = opts || {};\n"
  "  var maxDepth = opts.depth === undefined ? 2 : opts.depth;\n"
  "  var maxArr = opts.maxArrayLength === undefined ? 100 : opts.maxArrayLength;\n"
  "  function insp(x, depth){\n"
  "    var t = typeof x;\n"
  "    if (t === 'string') return \"'\" + x.replace(/\\\\/g,'\\\\\\\\').replace(/'/g,\"\\\\'\").replace(/\\n/g,'\\\\n') + \"'\";\n"
  "    if (t === 'number' || t === 'boolean' || t === 'undefined') return String(x);\n"
  "    if (x === null) return 'null';\n"
  "    if (t === 'symbol') return String(x);\n"
  "    if (t === 'bigint') return String(x) + 'n';\n"
  "    if (t === 'function') return '[Function: ' + (x.name || 'anonymous') + ']';\n"
  "    if (x instanceof Error) return x.stack || (x.name + ': ' + x.message);\n"
  "    var isArr = Array.isArray(x);\n"
  "    if (isArr || t === 'object') {\n"
  "      if (depth > maxDepth) return isArr ? '[Array]' : '[Object]';\n"
  "      if (isArr) {\n"
  "        if (x.length === 0) return '[]';\n"
  "        var n = x.length, lim = maxArr === null ? n : Math.min(n, maxArr);\n"
  "        var parts = [];\n"
  "        for (var i=0;i<lim;i++) parts.push(i in x ? insp(x[i], depth+1) : '<' + i + ' empty>');\n"
  "        if (lim < n) parts.push('... ' + (n - lim) + ' more items');\n"
  "        return '[ ' + parts.join(', ') + ' ]';\n"
  "      }\n"
  "      var keys = Object.keys(x);\n"
  "      if (keys.length === 0) return '{}';\n"
  "      var parts = [];\n"
  "      for (var i=0;i<keys.length;i++){\n"
  "        var k = keys[i];\n"
  "        var keyStr = /^[A-Za-z_$][A-Za-z0-9_$]*$/.test(k) ? k : \"'\" + k + \"'\";\n"
  "        parts.push(keyStr + ': ' + insp(x[k], depth+1));\n"
  "      }\n"
  "      return '{ ' + parts.join(', ') + ' }';\n"
  "    }\n"
  "    return String(x);\n"
  "  }\n"
  "  return insp(v, 0);\n"
  "})\n"
;

#endif
