#ifndef __JSRT_NODE_INSPECT_JS_H__
#define __JSRT_NODE_INSPECT_JS_H__

/* Node.js util.inspect compact formatter (embedded JS) */
static const char JSRT_INSPECT_JS[] =
  "(function(v){\n"
  "  function insp(x, depth){\n"
  "    if (depth > 20) return '[Object]';\n"
  "    var t = typeof x;\n"
  "    if (t === 'string') return \"'\" + x.replace(/\\\\/g,'\\\\\\\\').replace(/'/g,\"\\\\'\").replace(/\\n/g,'\\\\n') + \"'\";\n"
  "    if (t === 'number' || t === 'boolean' || t === 'undefined') return String(x);\n"
  "    if (x === null) return 'null';\n"
  "    if (t === 'function') return '[Function: ' + (x.name || 'anonymous') + ']';\n"
  "    if (x instanceof Error) return x.stack || (x.name + ': ' + x.message);\n"
  "    if (Array.isArray(x)) {\n"
  "      if (x.length === 0) return '[]';\n"
  "      var parts = [];\n"
  "      for (var i=0;i<x.length;i++) parts.push(i in x ? insp(x[i], depth+1) : '<' + i + ' empty>');\n"
  "      return '[ ' + parts.join(', ') + ' ]';\n"
  "    }\n"
  "    if (t === 'object') {\n"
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
