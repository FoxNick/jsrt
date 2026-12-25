/**
 * Node.js Async Hooks Implementation
 *
 * Provides minimal async hooks compatibility for React DOM and other packages
 * that depend on async_hooks functionality.
 */

#include "async_hooks.h"
#include <stdlib.h>
#include <string.h>
#include "../../runtime.h"
#include "../../util/debug.h"

// Global async ID counter
static async_id_t next_async_id = 1;

// Forward declarations
static JSValue js_async_hooks_enable(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue js_async_hooks_disable(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue js_async_local_storage_run(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue js_async_local_storage_getStore(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue js_async_local_storage_exit(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

// Create async ID
static JSValue js_async_hooks_create_hook(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Node semantics: createHook(callbacks) returns an AsyncHook instance with
  // enable()/disable() methods returning the hook (chainable). jsrt does not
  // instrument async resources yet, but the object shape must match Node so
  // bundles that call hook.enable() do not crash on a numeric return value.
  JSValue hook = JS_NewObject(ctx);
  if (JS_IsException(hook)) return hook;

  async_id_t id = next_async_id++;
  JS_SetPropertyStr(ctx, hook, "asyncId", JS_NewInt64(ctx, (int64_t)id));
  JS_SetPropertyStr(ctx, hook, "_enabled", JS_FALSE);
  JS_SetPropertyStr(ctx, hook, "enable",
                    JS_NewCFunction(ctx, js_async_hooks_enable, "enable", 0));
  JS_SetPropertyStr(ctx, hook, "disable",
                    JS_NewCFunction(ctx, js_async_hooks_disable, "disable", 0));

  // Retain callback functions on the hook object (ownership transferred to JS).
  static const char* cb_names[] = {
      "init", "before", "after", "idle", "destroy", "promiseResolve", NULL};
  if (argc >= 1 && JS_IsObject(argv[0])) {
    for (int i = 0; cb_names[i]; i++) {
      JSValue cb = JS_GetPropertyStr(ctx, argv[0], cb_names[i]);
      if (JS_IsFunction(ctx, cb)) {
        JS_SetPropertyStr(ctx, hook, cb_names[i], cb);
      } else {
        JS_FreeValue(ctx, cb);
      }
    }
  }

  return hook;
}

// Create async resource
static JSValue js_async_hooks_create_async_resource(JSContext* ctx, JSValueConst this_val, int argc,
                                                    JSValueConst* argv) {
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "asyncResource expects at least 2 arguments");
  }

  // Get type and trigger ID
  const char* type = JS_ToCString(ctx, argv[0]);
  if (!type) {
    return JS_EXCEPTION;
  }

  int32_t trigger_id;
  if (JS_ToInt32(ctx, &trigger_id, argv[1]) < 0) {
    JS_FreeCString(ctx, type);
    return JS_EXCEPTION;
  }

  // Create resource object
  JSValue resource = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, resource, "asyncId", JS_NewInt32(ctx, next_async_id++));
  JS_SetPropertyStr(ctx, resource, "triggerAsyncId", JS_NewInt32(ctx, trigger_id));
  JS_SetPropertyStr(ctx, resource, "type", JS_NewString(ctx, type));

  JS_FreeCString(ctx, type);
  return resource;
}

// Get execution async ID
static JSValue js_async_hooks_execution_async_id(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Simplified: return a fake ID
  return JS_NewInt32(ctx, 1);
}

// Get trigger async ID
static JSValue js_async_hooks_trigger_async_id(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Simplified: return a fake trigger ID
  return JS_NewInt32(ctx, 0);
}

// Enable/Disable async hooks. Node semantics: both return the hook instance
// (this), enabling chaining. jsrt's event loop has no async-hook instrumentation
// points yet, so enabling tracks the enabled state but does not emit callbacks.
static JSValue js_async_hooks_enable(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JS_SetPropertyStr(ctx, this_val, "_enabled", JS_TRUE);
  return JS_DupValue(ctx, this_val);
}

static JSValue js_async_hooks_disable(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JS_SetPropertyStr(ctx, this_val, "_enabled", JS_FALSE);
  return JS_DupValue(ctx, this_val);
}

// Capsid ALS-ISO-01 snapshot model: the engine carries an immutable
// AsyncLocalStorage snapshot slot on JSContext (propagated across jobs).
// The snapshot is a global Map (instance -> store). `run()` clones the
// current snapshot, writes `this -> store`, and installs it in the engine
// slot for the callback's duration (the slot then propagates through
// promises/timers/await). `getStore()` reads its own slot from the current
// snapshot. `exit()` swaps the instance out and runs the callback under the
// outer snapshot. The helper below clones a Map (`new Map(snapshot)`);
// `new Map(undefined)` yields an empty Map, which is the desired semantics.
static JSValue js_als_clone_map(JSContext* ctx, JSValueConst snapshot) {
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue map_ctor = JS_GetPropertyStr(ctx, global, "Map");
  JSValue cloned = JS_CallConstructor(ctx, map_ctor, 1, &snapshot);
  JS_FreeValue(ctx, map_ctor);
  JS_FreeValue(ctx, global);
  return cloned;
}

static JSValue js_als_map_get(JSContext* ctx, JSValueConst snapshot, JSValueConst key) {
  if (!JS_IsObject(snapshot))
    return JS_UNDEFINED;
  JSValue get_fn = JS_GetPropertyStr(ctx, snapshot, "get");
  JSValue store = JS_UNDEFINED;
  if (JS_IsFunction(ctx, get_fn))
    store = JS_Call(ctx, get_fn, snapshot, 1, &key);
  JS_FreeValue(ctx, get_fn);
  return store;
}

static JSValue js_als_map_set(JSContext* ctx, JSValueConst snapshot, JSValueConst key, JSValueConst store) {
  JSValue set_fn = JS_GetPropertyStr(ctx, snapshot, "set");
  JSValueConst set_args[2] = {key, store};
  JSValue ret = JS_UNDEFINED;
  if (JS_IsFunction(ctx, set_fn))
    ret = JS_Call(ctx, set_fn, snapshot, 2, set_args);
  JS_FreeValue(ctx, set_fn);
  JS_FreeValue(ctx, ret);
}

// Simple AsyncLocalStorage constructor function
static JSValue js_async_local_storage_constructor(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Create a new object with methods attached. Per-instance state lives in
  // the engine snapshot Map (keyed by the instance object itself).
  JSValue obj = JS_NewObject(ctx);

  // Add methods directly to the object (simpler approach)
  JS_SetPropertyStr(ctx, obj, "run", JS_NewCFunction(ctx, js_async_local_storage_run, "run", 3));
  JS_SetPropertyStr(ctx, obj, "getStore", JS_NewCFunction(ctx, js_async_local_storage_getStore, "getStore", 0));
  JS_SetPropertyStr(ctx, obj, "exit", JS_NewCFunction(ctx, js_async_local_storage_exit, "exit", 2));

  return obj;
}

// AsyncLocalStorage instance methods
static JSValue js_async_local_storage_run(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "AsyncLocalStorage.run() requires at least 2 arguments");
  }

  JSValue store = argv[0];
  JSValue func = argv[1];

  if (!JS_IsFunction(ctx, func)) {
    return JS_ThrowTypeError(ctx, "Second argument must be a function");
  }

  // Clone the current snapshot, register this instance's store, and install
  // it in the engine slot. JS_SwapAsyncLocalSnapshot consumes the new
  // snapshot and returns the previous slot value (owned reference).
  JSValue current = JS_GetAsyncLocalSnapshot(ctx);
  JSValue next = js_als_clone_map(ctx, current);
  JS_FreeValue(ctx, current);
  js_als_map_set(ctx, next, this_val, store);
  JSValue engine_prev = JS_SwapAsyncLocalSnapshot(ctx, next);

  // Call the function with remaining arguments
  JSValue ret;
  if (argc > 2) {
    JSValueConst* args = &argv[2];
    ret = JS_Call(ctx, func, JS_UNDEFINED, argc - 2, args);
  } else {
    ret = JS_Call(ctx, func, JS_UNDEFINED, 0, NULL);
  }

  // Restore the engine slot: Swap consumes engine_prev (the snapshot the
  // callback ran under) and returns the outer snapshot, which we release.
  JSValue restored = JS_SwapAsyncLocalSnapshot(ctx, engine_prev);
  JS_FreeValue(ctx, restored);
  return ret;
}

static JSValue js_async_local_storage_getStore(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue snapshot = JS_GetAsyncLocalSnapshot(ctx);
  JSValue store = js_als_map_get(ctx, snapshot, this_val);
  JS_FreeValue(ctx, snapshot);
  return store;
}

static JSValue js_async_local_storage_exit(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "AsyncLocalStorage.exit() requires at least 1 argument");
  }

  JSValue func = argv[0];
  if (!JS_IsFunction(ctx, func)) {
    return JS_ThrowTypeError(ctx, "First argument must be a function");
  }

  // Swap the instance out of the current snapshot so the callback runs
  // without this AsyncLocalStorage's store (Node.js exit semantics).
  JSValue current = JS_GetAsyncLocalSnapshot(ctx);
  JSValue next = js_als_clone_map(ctx, current);
  JS_FreeValue(ctx, current);
  js_als_map_set(ctx, next, this_val, JS_UNDEFINED);
  JSValue engine_prev = JS_SwapAsyncLocalSnapshot(ctx, next);

  // Call the function with remaining arguments
  JSValue ret;
  if (argc > 1) {
    JSValueConst* args = &argv[1];
    ret = JS_Call(ctx, func, JS_UNDEFINED, argc - 1, args);
  } else {
    ret = JS_Call(ctx, func, JS_UNDEFINED, 0, NULL);
  }

  // Restore the previous engine slot: Swap consumes engine_prev (the snapshot
  // the callback ran under) and returns the installed one, released here.
  JSValue restored = JS_SwapAsyncLocalSnapshot(ctx, engine_prev);
  JS_FreeValue(ctx, restored);
  return ret;
}

// Initialize AsyncLocalStorage class
static JSValue js_async_hooks_init_async_local_storage(JSContext* ctx) {
  JSValue async_local_storage =
      JS_NewCFunction2(ctx, js_async_local_storage_constructor, "AsyncLocalStorage", 1, JS_CFUNC_constructor, 0);
  return async_local_storage;
}

// AsyncResource constructor
static JSValue js_async_hooks_async_resource_constructor(JSContext* ctx, JSValueConst new_target, int argc,
                                                          JSValueConst* argv) {
  JSValue obj;
  if (JS_IsObject(new_target)) {
    JSValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
    if (JS_IsObject(proto)) {
      obj = JS_NewObjectProto(ctx, proto);
    } else {
      obj = JS_NewObject(ctx);
    }
    JS_FreeValue(ctx, proto);
  } else {
    obj = JS_NewObject(ctx);
  }

  // Set default properties
  JS_SetPropertyStr(ctx, obj, "asyncId", JS_NewInt32(ctx, 0));
  JS_SetPropertyStr(ctx, obj, "triggerAsyncId", JS_NewInt32(ctx, 0));

  // Store the type if provided
  if (argc > 0 && JS_IsString(argv[0])) {
    JS_SetPropertyStr(ctx, obj, "type", JS_DupValue(ctx, argv[0]));
  }

  return obj;
}

// AsyncResource.runInAsyncScope
static JSValue js_async_hooks_run_in_async_scope(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
    return JS_ThrowTypeError(ctx, "Expected a function as first argument");
  }
  // Simply call the function - no real async scope tracking
  JSValue result = JS_Call(ctx, argv[0], JS_UNDEFINED, argc > 1 ? argc - 1 : 0, argc > 1 ? &argv[1] : NULL);
  return result;
}

// AsyncResource.bind
static JSValue js_async_hooks_async_resource_bind(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
    return JS_ThrowTypeError(ctx, "Expected a function as first argument");
  }
  // Return the function as-is (no real binding)
  return JS_DupValue(ctx, argv[0]);
}

// AsyncResource.asyncId method
static JSValue js_async_hooks_async_id_method(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  return JS_NewInt32(ctx, 0);
}

// Initialize async hooks module
JSValue JSRT_InitNodeAsyncHooks(JSContext* ctx) {
  JSValue async_hooks = JS_NewObject(ctx);

  // Main hook creation function
  JS_SetPropertyStr(ctx, async_hooks, "createHook", JS_NewCFunction(ctx, js_async_hooks_create_hook, "createHook", 4));

  // Async resource functions
  JS_SetPropertyStr(ctx, async_hooks, "createAsyncResource",
                    JS_NewCFunction(ctx, js_async_hooks_create_async_resource, "createAsyncResource", 3));

  // Execution tracking
  JS_SetPropertyStr(ctx, async_hooks, "executionAsyncId",
                    JS_NewCFunction(ctx, js_async_hooks_execution_async_id, "executionAsyncId", 0));
  JS_SetPropertyStr(ctx, async_hooks, "triggerAsyncId",
                    JS_NewCFunction(ctx, js_async_hooks_trigger_async_id, "triggerAsyncId", 0));

  // Enable/disable functions
  JS_SetPropertyStr(ctx, async_hooks, "enable", JS_NewCFunction(ctx, js_async_hooks_enable, "enable", 1));
  JS_SetPropertyStr(ctx, async_hooks, "disable", JS_NewCFunction(ctx, js_async_hooks_disable, "disable", 1));

  // AsyncLocalStorage class
  JSValue async_local_storage = js_async_hooks_init_async_local_storage(ctx);
  JS_SetPropertyStr(ctx, async_hooks, "AsyncLocalStorage", async_local_storage);

  // AsyncResource class (needed for class extends)
  JSValue async_resource_ctor = JS_NewCFunction2(ctx, js_async_hooks_async_resource_constructor, "AsyncResource", 3,
                                                  JS_CFUNC_constructor, 0);
  JSValue async_resource_proto = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, async_resource_proto, "runInAsyncScope",
                    JS_NewCFunction(ctx, js_async_hooks_run_in_async_scope, "runInAsyncScope", 2));
  JS_SetPropertyStr(ctx, async_resource_proto, "bind",
                    JS_NewCFunction(ctx, js_async_hooks_async_resource_bind, "bind", 2));
  JS_SetPropertyStr(ctx, async_resource_proto, "asyncId",
                    JS_NewCFunction(ctx, js_async_hooks_async_id_method, "asyncId", 0));
  JS_SetPropertyStr(ctx, async_resource_proto, "triggerAsyncId",
                    JS_NewCFunction(ctx, js_async_hooks_async_id_method, "triggerAsyncId", 0));
  JS_SetPropertyStr(ctx, async_resource_proto, "emitDestroy",
                    JS_NewCFunction(ctx, js_async_hooks_async_id_method, "emitDestroy", 0));
  JS_SetPropertyStr(ctx, async_resource_ctor, "prototype", async_resource_proto);
  JS_SetPropertyStr(ctx, async_resource_ctor, "bind",
                    JS_NewCFunction(ctx, js_async_hooks_async_resource_bind, "bind", 2));
  JS_SetPropertyStr(ctx, async_hooks, "AsyncResource", async_resource_ctor);

  // Constants for hook types
  JSValue types = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, types, "INIT", JS_NewInt32(ctx, NODE_ASYNC_HOOK_INIT));
  JS_SetPropertyStr(ctx, types, "BEFORE", JS_NewInt32(ctx, NODE_ASYNC_HOOK_BEFORE));
  JS_SetPropertyStr(ctx, types, "AFTER", JS_NewInt32(ctx, NODE_ASYNC_HOOK_AFTER));
  JS_SetPropertyStr(ctx, types, "DESTROY", JS_NewInt32(ctx, NODE_ASYNC_HOOK_DESTROY));
  JS_SetPropertyStr(ctx, types, "PROMISE_RESOLVE", JS_NewInt32(ctx, NODE_ASYNC_HOOK_PROMISE_RESOLVE));
  JS_SetPropertyStr(ctx, async_hooks, "types", types);

  return async_hooks;
}

// ES module initialization
int js_node_async_hooks_init(JSContext* ctx, JSModuleDef* m) {
  JSValue async_hooks = JSRT_InitNodeAsyncHooks(ctx);

  // Export individual functions
  JS_SetModuleExport(ctx, m, "createHook", JS_GetPropertyStr(ctx, async_hooks, "createHook"));
  JS_SetModuleExport(ctx, m, "createAsyncResource", JS_GetPropertyStr(ctx, async_hooks, "createAsyncResource"));
  JS_SetModuleExport(ctx, m, "executionAsyncId", JS_GetPropertyStr(ctx, async_hooks, "executionAsyncId"));
  JS_SetModuleExport(ctx, m, "triggerAsyncId", JS_GetPropertyStr(ctx, async_hooks, "triggerAsyncId"));
  JS_SetModuleExport(ctx, m, "enable", JS_GetPropertyStr(ctx, async_hooks, "enable"));
  JS_SetModuleExport(ctx, m, "disable", JS_GetPropertyStr(ctx, async_hooks, "disable"));
  JS_SetModuleExport(ctx, m, "AsyncLocalStorage", JS_GetPropertyStr(ctx, async_hooks, "AsyncLocalStorage"));
  JS_SetModuleExport(ctx, m, "AsyncResource", JS_GetPropertyStr(ctx, async_hooks, "AsyncResource"));

  // Export the whole module as default
  JS_SetModuleExport(ctx, m, "default", async_hooks);

  return 0;
}