#include "../../util/debug.h"
#include "child_process_internal.h"

// Class definition for ChildProcess
static JSClassDef js_child_process_class = {
    "ChildProcess",
    .finalizer = js_child_process_finalizer,
};

__thread JSClassID js_child_process_class_id;

// CommonJS module initialization
JSValue JSRT_InitNodeChildProcess(JSContext* ctx) {
  JSRT_Debug("Initializing child_process module");

  JSValue cp = JS_NewObject(ctx);

  // Register ChildProcess class
  JS_NewClassID(&js_child_process_class_id);
  JS_NewClass(JS_GetRuntime(ctx), js_child_process_class_id, &js_child_process_class);

  // Create ChildProcess prototype
  JSValue child_proto = JS_NewObject(ctx);

  // Add ChildProcess methods
  JS_SetPropertyStr(ctx, child_proto, "kill", JS_NewCFunction(ctx, js_child_process_kill, "kill", 1));
  JS_SetPropertyStr(ctx, child_proto, "send", JS_NewCFunction(ctx, js_child_process_send, "send", 2));
  JS_SetPropertyStr(ctx, child_proto, "disconnect", JS_NewCFunction(ctx, js_child_process_disconnect, "disconnect", 0));
  JS_SetPropertyStr(ctx, child_proto, "ref", JS_NewCFunction(ctx, js_child_process_ref, "ref", 0));
  JS_SetPropertyStr(ctx, child_proto, "unref", JS_NewCFunction(ctx, js_child_process_unref, "unref", 0));

  JS_SetClassProto(ctx, js_child_process_class_id, child_proto);

  // Export module functions
  JS_SetPropertyStr(ctx, cp, "spawn", JS_NewCFunction(ctx, js_child_process_spawn, "spawn", 3));
  JSValue exec_fn = JS_NewCFunction(ctx, js_child_process_exec, "exec", 3);
  JSValue exec_file_fn = JS_NewCFunction(ctx, js_child_process_exec_file, "execFile", 4);
  JS_SetPropertyStr(ctx, cp, "exec", exec_fn);
  JS_SetPropertyStr(ctx, cp, "execFile", exec_file_fn);
  JS_SetPropertyStr(ctx, cp, "fork", JS_NewCFunction(ctx, js_child_process_fork, "fork", 3));
  JS_SetPropertyStr(ctx, cp, "spawnSync", JS_NewCFunction(ctx, js_child_process_spawn_sync, "spawnSync", 3));
  JS_SetPropertyStr(ctx, cp, "execSync", JS_NewCFunction(ctx, js_child_process_exec_sync, "execSync", 2));
  JS_SetPropertyStr(ctx, cp, "execFileSync", JS_NewCFunction(ctx, js_child_process_exec_file_sync, "execFileSync", 3));

  // Node.js standard: exec/execFile define util.promisify.custom so that
  // promisify(exec) resolves to { stdout, stderr } (an object with named
  // properties) instead of a bare [stdout, stderr] array. Without this,
  // `const { stdout } = await promisify(execFile)(...)` yields undefined and
  // callers that do stdout.match(...) crash.
  //
  // Do the whole setup in JavaScript via JS_Eval: at C module-init time the
  // built-in Symbol object may not be reachable through the C API the same way
  // it is at JS runtime, but inside evaluated JS, Symbol.for() always works.
  {
    const char* setup_code =
      "(function(cp) {"
      "  var sym = Symbol.for('nodejs.util.promisify.custom');"
      "  function makeCustom(original) {"
      "    return function() {"
      "      var callArgs = Array.prototype.slice.call(arguments);"
      "      var self = this;"
      "      return new Promise(function(resolve, reject) {"
      "        callArgs.push(function(err, stdout, stderr) {"
      "          var wantBuffer = false;"
      "          for (var i = 0; i < callArgs.length; i++) {"
      "            var o = callArgs[i];"
      "            if (o && typeof o === 'object' && o.encoding === 'buffer') wantBuffer = true;"
      "          }"
      "          function toStr(v) {"
      "            if (v == null) return '';"
      "            if (typeof v === 'string') return v;"
      "            if (typeof v.toString === 'function') return v.toString();"
      "            return String(v);"
      "          }"
      "          var out = wantBuffer ? stdout : toStr(stdout);"
      "          var errOut = wantBuffer ? stderr : toStr(stderr);"
      "          if (err) {"
      "            try { err.stdout = out; err.stderr = errOut; } catch (e2) {}"
      "            reject(err);"
      "          } else {"
      "            resolve({ stdout: out, stderr: errOut });"
      "          }"
      "        });"
      "        try { original.apply(self, callArgs); } catch (e3) { reject(e3); }"
      "      });"
      "    };"
      "  }"
      "  cp.exec[sym] = makeCustom(cp.exec);"
      "  cp.execFile[sym] = makeCustom(cp.execFile);"
      "})";
    JSValue setup_fn = JS_Eval(ctx, setup_code, strlen(setup_code),
                               "<child_process promisify.custom setup>", JS_EVAL_TYPE_GLOBAL);
    if (!JS_IsException(setup_fn)) {
      JSValue r = JS_Call(ctx, setup_fn, JS_UNDEFINED, 1, &cp);
      if (JS_IsException(r)) {
        JS_FreeValue(ctx, r);
      }
      JS_FreeValue(ctx, setup_fn);
      JSRT_Debug("child_process: promisify.custom installed");
    } else {
      JSRT_Debug("child_process: FAILED to install promisify.custom");
    }
  }

  return cp;
}

// ES Module initialization
int js_node_child_process_init(JSContext* ctx, JSModuleDef* m) {
  JSValue cp = JSRT_InitNodeChildProcess(ctx);

  // Set module exports
  JS_SetModuleExport(ctx, m, "spawn", JS_GetPropertyStr(ctx, cp, "spawn"));
  JS_SetModuleExport(ctx, m, "exec", JS_GetPropertyStr(ctx, cp, "exec"));
  JS_SetModuleExport(ctx, m, "execFile", JS_GetPropertyStr(ctx, cp, "execFile"));
  JS_SetModuleExport(ctx, m, "fork", JS_GetPropertyStr(ctx, cp, "fork"));
  JS_SetModuleExport(ctx, m, "spawnSync", JS_GetPropertyStr(ctx, cp, "spawnSync"));
  JS_SetModuleExport(ctx, m, "execSync", JS_GetPropertyStr(ctx, cp, "execSync"));
  JS_SetModuleExport(ctx, m, "execFileSync", JS_GetPropertyStr(ctx, cp, "execFileSync"));
  JS_SetModuleExport(ctx, m, "default", JS_DupValue(ctx, cp));

  JS_FreeValue(ctx, cp);
  return 0;
}
