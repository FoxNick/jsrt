#include <stdlib.h>
#include <string.h>
#include "../runtime.h"
#include "../util/debug.h"
#include "../util/jsutils.h"
#include "node_modules.h"
#include "process/process.h"
#include "process/process_node.h"
#include "../util/js_std_dump_error_value.h"

// Node.js immediate timer implementation
// setImmediate schedules a callback to be invoked in the next iteration of the event loop

typedef struct {
  JSContext* ctx;
  JSValue callback;
  JSValue* args;
  int argc;
  uint64_t immediate_id;
  uv_prepare_t prepare_handle;
  bool is_cleared;
  // AsyncLocalStorage snapshot captured at creation (capsid ALS-ISO-01 host
  // bridge: setImmediate fires from a uv_prepare with a direct JS_Call).
  JSValue als_snapshot;
} NodeImmediate;

// Per-thread state: each worker has its own JSRuntime/uv_loop on its own OS
// thread (uv_thread_create). A process-wide static array caused concurrent
// realloc/free and cross-runtime JSValue/JSContext misuse (reproduced as
// "[uninitialized]" uncaught exceptions under concurrent setImmediate).
static __thread uint64_t next_immediate_id = 1;
static __thread NodeImmediate** immediates = NULL;
static __thread size_t immediate_count = 0;
static __thread size_t immediate_capacity = 0;



// Add immediate to tracking array. Returns 0 on success, -1 on OOM.
static int add_immediate(NodeImmediate* immediate) {
  if (immediate_count >= immediate_capacity) {
    size_t new_capacity = immediate_capacity ? immediate_capacity * 2 : 8;
    if (new_capacity > SIZE_MAX / sizeof(NodeImmediate*))
      return -1;
    NodeImmediate** grown = realloc(immediates, new_capacity * sizeof(NodeImmediate*));
    if (!grown)
      return -1;
    immediates = grown;
    immediate_capacity = new_capacity;
  }
  immediates[immediate_count++] = immediate;
  return 0;
}

static void jsrt_immediate_run(NodeImmediate* immediate);

// Remove immediate from tracking array in O(1) via swap-with-last.
// The old code only NULLed the slot, so count never decreased and the array
// grew without bound under repeated setImmediate/clearImmediate cycles.
static void remove_immediate(uint64_t immediate_id) {
  for (size_t i = 0; i < immediate_count; i++) {
    if (immediates[i] && immediates[i]->immediate_id == immediate_id) {
      immediate_count--;
      immediates[i] = immediates[immediate_count];  // swap last into slot i
      immediates[immediate_count] = NULL;           // drop stale duplicate
      break;
    }
  }
}

// Release the JS references and heap memory owned by an immediate.
// Called either from the check callback (after the JS callback ran) or from
// the uv_close callback (when cleared before ever running).
static void immediate_release(NodeImmediate* immediate) {
  JSContext* ctx = immediate->ctx;
  JS_FreeValue(ctx, immediate->callback);
  JS_FreeValue(ctx, immediate->als_snapshot);
  for (int i = 0; i < immediate->argc; i++) {
    JS_FreeValue(ctx, immediate->args[i]);
  }
  free(immediate->args);
  immediate->args = NULL;
  free(immediate);
}

// uv_close is ASYNC: libuv still touches the handle memory after close() returns
// until this callback fires. The prepare_handle is embedded in NodeImmediate, so
// the whole struct must only be freed here, never inline after uv_close(NULL).
static void immediate_close_callback(uv_handle_t* handle) {
  NodeImmediate* immediate = (NodeImmediate*)handle->data;
  if (immediate) {
    immediate_release(immediate);
  }
}

// UV prepare callback - marks the immediate as ready to run.
//
// libuv's check phase runs *after* the poll phase. On this platform (Android
// under PRoot) uv__io_poll() blocks inside uv_run(UV_RUN_ONCE), so the check
// phase is never reached and a pending setImmediate callback simply never
// ran (verified with a standalone libuv program: a lone uv_check handle
// never fires, while uv_prepare always does).
//
// The prepare phase therefore runs the immediate callbacks. It sits before
// the poll phase of the current loop turn, i.e. before the next timers
// phase, so a setImmediate always wins over a setTimeout(fn, 0) scheduled in
// the same turn - which is Node's ordering (Node clamps the timeout to 1ms
// so it lands in a later timers phase, while the immediate runs in the check
// phase of the current turn).
static void immediate_prepare_callback(uv_prepare_t* prepare) {
  NodeImmediate* immediate = (NodeImmediate*)prepare->data;

  if (immediate->is_cleared) {
    // clearImmediate already stopped the handle and scheduled uv_close;
    // defer all cleanup to immediate_close_callback.
    return;
  }
  immediate->is_cleared = true;  // mark consumed to prevent any re-entry

  /*
   * Run the callback right here in the prepare phase.
   *
   * The prepare phase runs before the poll phase of the current loop turn,
   * i.e. before the next timers phase, so a setImmediate always wins over a
   * setTimeout(fn, 0) that was scheduled in the same turn - which is Node's
   * ordering (Node clamps the timeout to 1ms so it lands in a later timers
   * phase, while the immediate runs in the check phase of the current turn).
   *
   * The handle is stopped before running the callback so a re-entrant
   * clearImmediate() cannot touch a handle that is already consumed.
   */
  uv_prepare_stop(prepare);
  jsrt_immediate_run(immediate);
}

/*
 * Run one immediate callback.
 *
 * Node semantics: an exception thrown in an immediate callback is an
 * uncaught exception. Route it through process 'uncaughtException' so
 * listeners can handle it; otherwise defer the print-and-exit path.
 * Swallowing it here (the previous behaviour) made the error vanish
 * completely - no event, no stack trace, zero exit code.
 */
static void jsrt_immediate_run(NodeImmediate* immediate) {
  JSContext* ctx = immediate->ctx;

  // Run the callback under the snapshot captured at creation
  // (capsid ALS-ISO-01 host bridge), then restore the outer snapshot.
  // Swap consumes the installed reference, so dup the record's snapshot.
  JSValue als_fire = JS_DupValue(ctx, immediate->als_snapshot);
  JSValue als_prev = JS_SwapAsyncLocalSnapshot(ctx, als_fire);
  JSValue result = JS_Call(ctx, immediate->callback, JS_UNDEFINED, immediate->argc, immediate->args);
  JSValue als_restored = JS_SwapAsyncLocalSnapshot(ctx, als_prev);
  JS_FreeValue(ctx, als_restored);

  if (JS_IsException(result)) {
    JSValue e = JS_GetException(ctx);
    bool handled = jsrt_process_emit_uncaught_exception(ctx, e);
    if (!handled) {
      JSRT_Runtime* jsrt_rt = (JSRT_Runtime*)JS_GetRuntimeOpaque(JS_GetRuntime(ctx));
      if (jsrt_rt) {
        JSRT_RuntimeAddExceptionValue(jsrt_rt, e);
      } else {
        js_std_dump_error_value(ctx, e);
        JS_FreeValue(ctx, e);
      }
      /* Node exits with code 1 when an uncaught exception was not handled. */
      jsrt_process_set_exit_code_internal(ctx, 1);
    } else {
      JS_FreeValue(ctx, e);
    }
  }

  JS_FreeValue(ctx, result);

  /*
   * Node runs a microtask checkpoint after every immediate callback, so a
   * promise reaction scheduled by an immediate is drained before the next
   * immediate or timer callback.
   */
  {
    JSRT_Runtime* jsrt_rt = (JSRT_Runtime*)JS_GetRuntimeOpaque(JS_GetRuntime(ctx));
    if (jsrt_rt) {
      while (jsrt_process_has_next_tick(ctx) || JS_IsJobPending(JS_GetRuntime(ctx))) {
        if (!JSRT_RuntimeRunTicket(jsrt_rt)) break;
      }
    }
  }

  // The immediate has run: release the libuv handle. Free the struct only
  // from the close callback -- freeing here would be a use-after-free of the
  // libuv handle.
  remove_immediate(immediate->immediate_id);
  if (!uv_is_closing((uv_handle_t*)&immediate->prepare_handle)) {
    uv_close((uv_handle_t*)&immediate->prepare_handle, immediate_close_callback);
  }
}

// setImmediate(callback[, ...args])
static JSValue js_set_immediate(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "setImmediate requires a callback function");
  }

  if (!JS_IsFunction(ctx, argv[0])) {
    return JS_ThrowTypeError(ctx, "setImmediate callback must be a function");
  }

  // Create immediate structure
  NodeImmediate* immediate = calloc(1, sizeof(NodeImmediate));
  if (!immediate)
    return JS_ThrowOutOfMemory(ctx);
  immediate->ctx = ctx;
  immediate->callback = JS_DupValue(ctx, argv[0]);
  immediate->als_snapshot = JS_GetAsyncLocalSnapshot(ctx);
  immediate->immediate_id = next_immediate_id++;
  immediate->is_cleared = false;

  // Copy additional arguments
  immediate->argc = argc - 1;
  if (immediate->argc > 0) {
    immediate->args = malloc((size_t)immediate->argc * sizeof(JSValue));
    if (!immediate->args) {
      immediate_release(immediate);
      return JS_ThrowOutOfMemory(ctx);
    }
    for (int i = 0; i < immediate->argc; i++) {
      immediate->args[i] = JS_DupValue(ctx, argv[i + 1]);
    }
  } else {
    immediate->args = NULL;
  }

  // Get runtime and event loop
  JSRuntime* rt = JS_GetRuntime(ctx);
  JSRT_Runtime* jsrt_rt = (JSRT_Runtime*)JS_GetRuntimeOpaque(rt);
  uv_loop_t* loop = jsrt_rt->uv_loop;

  // Initialize UV prepare handle
  uv_prepare_init(loop, &immediate->prepare_handle);
  immediate->prepare_handle.data = immediate;

  // Track the immediate before starting the handle so the callback always
  // finds it (and can remove it) even on a synchronous loop turn.
  if (add_immediate(immediate) < 0) {
    uv_close((uv_handle_t*)&immediate->prepare_handle, immediate_close_callback);
    return JS_ThrowOutOfMemory(ctx);
  }

  // Start the handle - this will execute in the next loop iteration
  uv_prepare_start(&immediate->prepare_handle, immediate_prepare_callback);

  // Return the immediate ID (as number for simplicity)
  return JS_NewInt64(ctx, immediate->immediate_id);
}

// clearImmediate(immediate)
static JSValue js_clear_immediate(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_UNDEFINED;
  }

  uint64_t immediate_id;
  if (JS_ToInt64(ctx, (int64_t*)&immediate_id, argv[0]) < 0) {
    return JS_UNDEFINED;  // Silently ignore invalid IDs like Node.js
  }

  // Find and clear the immediate
  for (size_t i = 0; i < immediate_count; i++) {
    if (immediates[i] && immediates[i]->immediate_id == immediate_id) {
      NodeImmediate* immediate = immediates[i];
      if (immediate->is_cleared) {
        break;  // already consumed or cleared
      }
      immediate->is_cleared = true;
      uv_prepare_stop(&immediate->prepare_handle);
      // Remove from tracking now; free the struct + JS refs in the close
      // callback (uv_close is async, the handle memory is still in use).
      remove_immediate(immediate_id);
      uv_close((uv_handle_t*)&immediate->prepare_handle, immediate_close_callback);
      break;
    }
  }

  return JS_UNDEFINED;
}

// Promise-based setImmediate implementation
// Node.js signature: setImmediate([value]) -> Promise<value>
static JSValue js_timers_promise_set_immediate(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Create promise capability functions
  JSValue promise_funcs[2];
  JSValue promise = JS_NewPromiseCapability(ctx, promise_funcs);
  if (JS_IsException(promise)) {
    return promise;
  }
  JSValue resolve_func = promise_funcs[0];
  JSValue reject_func = promise_funcs[1];

  // Optional value to resolve with (Node resolves the promise with `value`).
  JSValue value = (argc > 0) ? JS_DupValue(ctx, argv[0]) : JS_UNDEFINED;

  // Schedule the immediate with a boundary function that resolves(value).
  const char* code =
      "(function(resolve, value) {"
      "  setImmediate(function() { resolve(value); });"
      "})";
  JSValue fn = jsrt_cached_fn(ctx, "timers_promises_setImmediate", code,
                             strlen(code), "<timers/promises.setImmediate>");
  JSValue immediate_args[2];
  immediate_args[0] = JS_DupValue(ctx, resolve_func);
  immediate_args[1] = value;
  JSValue immediate_result = JS_IsException(fn)
      ? fn
      : JS_Call(ctx, fn, JS_UNDEFINED, 2, immediate_args);
  JS_FreeValue(ctx, immediate_args[0]);
  JS_FreeValue(ctx, immediate_args[1]);
  if (!JS_IsException(fn)) JS_FreeValue(ctx, fn);

  // If immediate scheduling failed, reject the promise
  if (JS_IsException(immediate_result)) {
    JSValue error = JS_GetException(ctx);
    JSValue call_result = JS_Call(ctx, reject_func, JS_UNDEFINED, 1, &error);
    if (!JS_IsException(call_result)) {
      JS_FreeValue(ctx, call_result);
    }
    JS_FreeValue(ctx, error);
    JS_FreeValue(ctx, resolve_func);
    JS_FreeValue(ctx, reject_func);
    return promise;
  }

  JS_FreeValue(ctx, immediate_result);
  JS_FreeValue(ctx, resolve_func);
  JS_FreeValue(ctx, reject_func);

  return promise;
}

// Promise-based setTimeout implementation (timers/promises.setTimeout)
// Node.js signature: setTimeout(delay[, value]) -> Promise<value>
static JSValue js_timers_promise_set_timeout(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)this_val;

  // Determine delay (default 1ms per Node.js spec)
  int64_t delay = 1;
  if (argc > 0 && !JS_IsUndefined(argv[0])) {
    if (JS_ToInt64(ctx, &delay, argv[0]) != 0) {
      delay = 1;
    }
    if (delay < 0) {
      delay = 0;
    }
  }

  // Optional value to resolve with (default undefined)
  JSValue value = (argc > 1 && !JS_IsUndefined(argv[1])) ? argv[1] : JS_UNDEFINED;

  // Use a small JS wrapper so we can pass `value` to the resolve callback via
  // the global setTimeout. This keeps the implementation consistent with
  // Node.js timers/promises semantics.
  const char* code =
      "(function(delay, value) {"
      "  return new Promise(function(resolve) {"
      "    setTimeout(function() { resolve(value); }, delay);"
      "  });"
      "})";

  JSValue factory = jsrt_cached_fn(ctx, "timers_promises_setTimeout", code,
                                   strlen(code), "<timers/promises.setTimeout>");
  if (JS_IsException(factory)) {
    return factory;
  }

  JSValue args[2];
  args[0] = JS_NewInt64(ctx, delay);
  args[1] = JS_DupValue(ctx, value);

  JSValue result = JS_Call(ctx, factory, JS_UNDEFINED, 2, args);

  JS_FreeValue(ctx, args[0]);
  JS_FreeValue(ctx, args[1]);
  JS_FreeValue(ctx, factory);

  return result;
}

// Promise-based setInterval implementation (timers/promises.setInterval)
// Node.js signature: setInterval(delay[, value]) -> AsyncIterable
static JSValue js_timers_promise_set_interval(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)this_val;

  int64_t delay = 1;
  if (argc > 0 && !JS_IsUndefined(argv[0])) {
    if (JS_ToInt64(ctx, &delay, argv[0]) != 0) {
      delay = 1;
    }
    if (delay < 0) {
      delay = 0;
    }
  }

  JSValue value = (argc > 1 && !JS_IsUndefined(argv[1])) ? argv[1] : JS_UNDEFINED;

  // Build an async iterable that resolves to `value` every `delay` ms.
  const char* code =
      "(function(delay, value) {"
      "  var stopped = false;"
      "  return {"
      "    [Symbol.asyncIterator]: function() {"
      "      return {"
      "        next: function() {"
      "          if (stopped) { return Promise.resolve({ value: undefined, done: true }); }"
      "          return new Promise(function(resolve) {"
      "            setTimeout(function() { resolve({ value: value, done: false }); }, delay);"
      "          });"
      "        },"
      "        return: function() { stopped = true; return Promise.resolve({ value: undefined, done: true }); }"
      "      };"
      "    }"
      "  };"
      "})";

  JSValue factory = jsrt_cached_fn(ctx, "timers_promises_setInterval", code,
                                   strlen(code), "<timers/promises.setInterval>");
  if (JS_IsException(factory)) {
    return factory;
  }

  JSValue args[2];
  args[0] = JS_NewInt64(ctx, delay);
  args[1] = JS_DupValue(ctx, value);

  JSValue result = JS_Call(ctx, factory, JS_UNDEFINED, 2, args);

  JS_FreeValue(ctx, args[0]);
  JS_FreeValue(ctx, args[1]);
  JS_FreeValue(ctx, factory);

  return result;
}

// Add Node.js timer globals to global object
void JSRT_AddNodeTimerGlobals(JSContext* ctx) {
  JSValue global = JS_GetGlobalObject(ctx);

  JS_SetPropertyStr(ctx, global, "setImmediate", JS_NewCFunction(ctx, js_set_immediate, "setImmediate", 1));
  JS_SetPropertyStr(ctx, global, "clearImmediate", JS_NewCFunction(ctx, js_clear_immediate, "clearImmediate", 1));

  JS_FreeValue(ctx, global);
}

// Enhanced timers module initialization
JSValue JSRT_InitNodeTimers(JSContext* ctx) {
  JSValue timers = JS_NewObject(ctx);

  // Immediate timers.
  // Use the very same function objects that are registered as globals so that
  // require('timers').clearImmediate() can cancel a global setImmediate()
  // (they used to be two separate implementations with separate id spaces).
  JS_SetPropertyStr(ctx, timers, "setImmediate", JS_NewCFunction(ctx, js_set_immediate, "setImmediate", 1));
  JS_SetPropertyStr(ctx, timers, "clearImmediate", JS_NewCFunction(ctx, js_clear_immediate, "clearImmediate", 1));

  // Re-export the global timer functions so that `require('timers')` exposes the
  // full Node.js surface: setTimeout, clearTimeout, setInterval, clearInterval.
  // These are the same function objects registered as globals by the standard
  // timer module (see std/timer.c), so behaviour stays identical.
  JSValue global = JS_GetGlobalObject(ctx);
  JS_SetPropertyStr(ctx, timers, "setTimeout", JS_GetPropertyStr(ctx, global, "setTimeout"));
  JS_SetPropertyStr(ctx, timers, "clearTimeout", JS_GetPropertyStr(ctx, global, "clearTimeout"));
  JS_SetPropertyStr(ctx, timers, "setInterval", JS_GetPropertyStr(ctx, global, "setInterval"));
  JS_SetPropertyStr(ctx, timers, "clearInterval", JS_GetPropertyStr(ctx, global, "clearInterval"));
  JS_FreeValue(ctx, global);

  // Active timer list tracking (for debugging)
  JSValue active_immediates = JS_NewArray(ctx);
  JS_SetPropertyStr(ctx, timers, "_activeImmediates", active_immediates);

  // timers/promises sub-object (Node.js exposes this as `require('timers').promises`)
  JSValue promises = JSRT_InitNodeTimersPromises(ctx);
  JS_SetPropertyStr(ctx, timers, "promises", promises);

  return timers;
}

// Timers module ES module initialization
int js_node_timers_init(JSContext* ctx, JSModuleDef* m) {
  JSValue timers = JSRT_InitNodeTimers(ctx);

  // Export individual functions
  JS_SetModuleExport(ctx, m, "setImmediate", JS_GetPropertyStr(ctx, timers, "setImmediate"));
  JS_SetModuleExport(ctx, m, "clearImmediate", JS_GetPropertyStr(ctx, timers, "clearImmediate"));
  JS_SetModuleExport(ctx, m, "setTimeout", JS_GetPropertyStr(ctx, timers, "setTimeout"));
  JS_SetModuleExport(ctx, m, "clearTimeout", JS_GetPropertyStr(ctx, timers, "clearTimeout"));
  JS_SetModuleExport(ctx, m, "setInterval", JS_GetPropertyStr(ctx, timers, "setInterval"));
  JS_SetModuleExport(ctx, m, "clearInterval", JS_GetPropertyStr(ctx, timers, "clearInterval"));
  JS_SetModuleExport(ctx, m, "promises", JS_GetPropertyStr(ctx, timers, "promises"));

  // Export the whole module as default
  JS_SetModuleExport(ctx, m, "default", timers);

  return 0;
}

// timers/promises module initialization
JSValue JSRT_InitNodeTimersPromises(JSContext* ctx) {
  JSValue timers_promises = JS_NewObject(ctx);

  // Promise-based immediate timer
  JS_SetPropertyStr(ctx, timers_promises, "setImmediate",
                    JS_NewCFunction(ctx, js_timers_promise_set_immediate, "setImmediate", 1));

  // Promise-based setTimeout
  JS_SetPropertyStr(ctx, timers_promises, "setTimeout",
                    JS_NewCFunction(ctx, js_timers_promise_set_timeout, "setTimeout", 2));

  // Promise-based setInterval (returns an async iterable)
  JS_SetPropertyStr(ctx, timers_promises, "setInterval",
                    JS_NewCFunction(ctx, js_timers_promise_set_interval, "setInterval", 2));

  return timers_promises;
}

// timers/promises ES module initialization
int js_node_timers_promises_init(JSContext* ctx, JSModuleDef* m) {
  JSValue timers_promises = JSRT_InitNodeTimersPromises(ctx);

  // Export individual functions
  JS_SetModuleExport(ctx, m, "setImmediate", JS_GetPropertyStr(ctx, timers_promises, "setImmediate"));
  JS_SetModuleExport(ctx, m, "setTimeout", JS_GetPropertyStr(ctx, timers_promises, "setTimeout"));
  JS_SetModuleExport(ctx, m, "setInterval", JS_GetPropertyStr(ctx, timers_promises, "setInterval"));

  // Export the whole module as default
  JS_SetModuleExport(ctx, m, "default", timers_promises);

  return 0;
}
