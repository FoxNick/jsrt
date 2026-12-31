#include "runtime.h"

#include <quickjs.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <uv.h>

#include "crypto/crypto.h"
#include "http/fetch.h"
#include "node/websocket.h"
#include "runtime_sab.h"
#include "util/dns_cache.h"
#include "module/core/module_context.h"
#include "module/core/module_loader.h"
#include "module/module.h"
#include "module/protocols/file_handler.h"
#include "module/protocols/data_handler.h"
#include "module/protocols/protocol_registry.h"
#include "node/process/process_node.h"
#include "node/node_modules.h"
#include "module/loaders/esm_loader.h"
#include "node/module/compile_cache.h"
#include "node/module/error_stack.h"
#include "node/module/hooks.h"
#include "node/module/sourcemap.h"
#include "node/net/net_internal.h"
#include "node/node_modules.h"
#include "node/process/process.h"
#include "node/process/process_node.h"
#include "node/process/process_state.h"
#include "node/worker_threads.h"
#include "runtime/node_compat_js.h"

// Forward declaration to avoid including node_buffer.h which conflicts with system headers
JSValue JSRT_InitNodeBuffer(JSContext* ctx);
#include "std/abort.h"
#include "std/base64.h"
#include "std/blob.h"
#include "std/clone.h"
#include "std/console.h"
#include "std/dom.h"
#include "std/encoding.h"
#include "std/event.h"
#include "std/ffi.h"
#include "std/formdata.h"
#include "std/microtask.h"
#include "std/navigator.h"
#include "std/performance.h"
#include "std/streams.h"
#include "std/timer.h"
#include "std/webassembly.h"
#include "url/url.h"
#include "util/debug.h"
#include "util/file.h"
#include "util/jsutils.h"
#include "util/path.h"

static void jsrt_debug_dump_handles(uv_loop_t* loop);

static void JSRT_RuntimeCloseWalkCallback(uv_handle_t* handle, void* arg) {
  if (!uv_is_closing(handle)) {
    // Reference the handle before closing to ensure the event loop processes it
    if (!uv_has_ref(handle)) {
      uv_ref(handle);
    }
    uv_close(handle, NULL);
  }
}

static void jsrt_set_constructor_prototype(JSRT_Runtime* rt, const char* ctor_name, JSValue* args, int argc) {
  JSContext* ctx = rt->ctx;
  JSValue ctor = JS_GetPropertyStr(ctx, rt->global, ctor_name);
  if (JS_IsException(ctor)) {
    JSRT_Debug("Constructor '%s' unavailable", ctor_name);
    JS_FreeValue(ctx, ctor);
    return;
  }

  JSValue existing_proto = JS_GetPropertyStr(ctx, ctor, "prototype");
  bool need_define = !JS_IsObject(existing_proto);
  JS_FreeValue(ctx, existing_proto);

  if (need_define) {
    JSValue instance = JS_CallConstructor(ctx, ctor, argc, args);
    if (!JS_IsException(instance)) {
      JSValue proto = JS_GetPrototype(ctx, instance);
      if (!JS_IsException(proto) && JS_IsObject(proto)) {
        JS_SetPropertyStr(ctx, ctor, "prototype", JS_DupValue(ctx, proto));
        JSRT_Debug("Set %s.prototype via helper", ctor_name);
      } else {
        JSRT_Debug("Failed to derive prototype for %s", ctor_name);
      }
      JS_FreeValue(ctx, proto);
      JS_FreeValue(ctx, instance);
    } else {
      JSRT_Debug("Failed to instantiate %s for prototype setup", ctor_name);
      JS_FreeValue(ctx, instance);
    }
  }

  JS_FreeValue(ctx, ctor);
}

static void jsrt_ensure_fetch_prototypes(JSRT_Runtime* rt) {
  JSContext* ctx = rt->ctx;

  JSValue request_args[1];
  request_args[0] = JS_NewString(ctx, "https://jsrt.local/");
  jsrt_set_constructor_prototype(rt, "Request", request_args, 1);
  JS_FreeValue(ctx, request_args[0]);

  JSValue response_args[1];
  response_args[0] = JS_NULL;
  jsrt_set_constructor_prototype(rt, "Response", response_args, 1);

  jsrt_set_constructor_prototype(rt, "Headers", NULL, 0);
}

/**
 * Setup Error.stack line number fix for CommonJS modules
 * QuickJS reports line numbers relative to wrapper code which has +1 offset
 */
static void jsrt_setup_error_stack_fix(JSRT_Runtime* rt) {
  JSContext* ctx = rt->ctx;

  // Inline Error.stack fix script
  // QuickJS doesn't use a getter for Error.prototype.stack, it's a regular property
  // We need to override it when errors are created, not at the prototype level
  // CommonJS wrapper adds 2 lines (function header + registration), so subtract 2 from line numbers
  const char* error_stack_fix =
      "globalThis.__jsrt_cjs_modules=globalThis.__jsrt_cjs_modules||new Set();"
      // Store cwd for path normalization - use try/catch for Android compatibility
      // where getcwd() may fail in sandboxed environments
      "let __jsrt_cwd='';"
      "try{__jsrt_cwd=(typeof process!=='undefined'&&typeof process.cwd==='function')?process.cwd()+'/':'';}catch(e){}"
      ;
      // NOTE: we deliberately do NOT wrap/replace the global Error constructor.
      // A JS wrapper that returns an Error object breaks the standard
      // derived prototype chain (x instanceof X becomes false),
      // which real Node libraries rely on (e.g. JsonDB distinguishing DataError
      // via instanceof).  Stack line-number fixing is deferred
      // to the error-reporting path instead of mutating the constructor.

  JSValue result = JS_Eval(ctx, error_stack_fix, strlen(error_stack_fix), "<error_stack_fix_cjs>", JS_EVAL_TYPE_GLOBAL);
  if (JS_IsException(result)) {
    JSRT_Debug("Failed to setup Error.stack fix for CommonJS");
    js_std_dump_error(ctx);
  }
  JS_FreeValue(ctx, result);
}

// Promise rejection tracker: surfaces unhandled rejections to process-level
// handlers (unhandledRejection / rejectionHandled) with Node.js timing.
// The engine notifies here the moment a promise rejects without handlers;
// instead of reporting immediately, the (promise, reason) pair is parked
// per-runtime and re-checked at the microtask checkpoint
// (JSRT_RuntimeFlushRejections from JSRT_RuntimeRunTicket). A handler
// attached within the same tick cancels the parked report, so the common
// "try { return await f() } catch {}" pattern never reports - matching
// V8/Node's maybeUnhandled checkpoint semantics.
static bool jsrt_runtime_cancel_rejection(JSRT_Runtime* rt, JSContext* ctx,
                                          JSValueConst promise);
static void jsrt_promise_rejection_tracker(JSContext* ctx, JSValueConst promise,
                                           JSValueConst reason, bool is_handled, void* opaque) {
  (void)opaque;
  (void)reason;
  /* Resolve the owning runtime via the JSRuntime opaque (set exactly once in
   * JSRT_RuntimeNew). JS_GetContextOpaque would be wrong here: vm/worker child
   * contexts carry their own context opaque, which is not a JSRT_Runtime*. */
  JSRT_Runtime* rt = (JSRT_Runtime*)JS_GetRuntimeOpaque(JS_GetRuntime(ctx));
  if (!rt) return;
  if (is_handled) {
    /* A handler was attached after the rejection: undo the pending report
     * parked earlier this tick (if any), and only then fire
     * 'rejectionHandled' - Node emits it only for previously-reported
     * rejections. */
    if (jsrt_runtime_cancel_rejection(rt, ctx, promise)) {
      jsrt_process_emit_rejection_handled(ctx, promise);
    }
  } else {
    if (rt->worker_script_mode) rt->worker_script_failed = true;
    /* Park instead of reporting immediately; the checkpoint decides. */
    JSRT_RuntimeTrackRejection(rt, promise, JS_DupValue(ctx, reason));
  }
}

/* ---- Deferred unhandled-rejection reporting (Node.js timing) ---- */

/* Park a rejected-without-handlers promise for the checkpoint re-check.
 * Takes ownership of `reason`. Single-threaded per runtime (workers own
 * their runtime), so the plain linked list needs no locking. */
void JSRT_RuntimeTrackRejection(JSRT_Runtime* rt, JSValueConst promise,
                                JSValue reason) {
  JSRT_RejectionEntry* e = malloc(sizeof(*e));
  if (!e) {
    /* OOM fallback: report immediately rather than silently dropping the
     * rejection, then release the owned reference. */
    jsrt_process_emit_unhandled_rejection(rt->ctx, reason, promise);
    JS_FreeValue(rt->ctx, reason);
    return;
  }
  e->next = NULL;
  e->ctx = rt->ctx;
  e->promise = JS_DupValue(rt->ctx, promise);
  e->reason = reason;
  JSRT_RejectionEntry** pp = (JSRT_RejectionEntry**)&rt->rejection_park_head;
  while (*pp)
    pp = &(*pp)->next;
  *pp = e;
}

/* Remove the parked entry for `promise` (same object identity) if present.
 * Returns true when an entry was removed (i.e. a report was cancelled). */
static bool jsrt_runtime_cancel_rejection(JSRT_Runtime* rt, JSContext* ctx,
                                          JSValueConst promise) {
  JSRT_RejectionEntry** pp = (JSRT_RejectionEntry**)&rt->rejection_park_head;
  void* key = JS_VALUE_GET_PTR(promise);
  while (*pp) {
    JSRT_RejectionEntry* e = *pp;
    if (e->ctx == ctx && JS_VALUE_GET_TAG(e->promise) == JS_TAG_OBJECT &&
        JS_VALUE_GET_PTR(e->promise) == key) {
      *pp = e->next;
      JS_FreeValue(ctx, e->promise);
      JS_FreeValue(ctx, e->reason);
      free(e);
      return true;
    }
    pp = &e->next;
  }
  return false;
}

/* Microtask checkpoint: report every parked rejection that is still
 * rejected-and-unhandled now that the tick's handlers had their chance.
 * Entries cancelled by a later handler-attach were already removed. */
void JSRT_RuntimeFlushRejections(JSRT_Runtime* rt) {
  JSRT_RejectionEntry** pp = (JSRT_RejectionEntry**)&rt->rejection_park_head;
  while (*pp) {
    JSRT_RejectionEntry* e = *pp;
    *pp = e->next;
    bool rejected = JS_PromiseState(e->ctx, e->promise) == JS_PROMISE_REJECTED;
    if (rejected) {
      jsrt_process_emit_unhandled_rejection(e->ctx, e->reason, e->promise);
    }
    JS_FreeValue(e->ctx, e->promise);
    JS_FreeValue(e->ctx, e->reason);
    free(e);
  }
}

/* Free any parked entries left at runtime teardown. */
void JSRT_RuntimeFreeRejectionList(JSRT_Runtime* rt) {
  JSRT_RejectionEntry* e = (JSRT_RejectionEntry*)rt->rejection_park_head;
  while (e) {
    JSRT_RejectionEntry* n = e->next;
    JS_FreeValue(e->ctx, e->promise);
    JS_FreeValue(e->ctx, e->reason);
    free(e);
    e = n;
  }
  rt->rejection_park_head = NULL;
}

JSRT_Runtime* JSRT_RuntimeNew() {
  JSRT_Runtime* rt = malloc(sizeof(JSRT_Runtime));
  if (rt == NULL) {
    fprintf(stderr, "Error: Failed to allocate JSRT_Runtime (out of memory)\n");
    fflush(stderr);
    return NULL;
  }
  memset(rt, 0, sizeof(JSRT_Runtime));

  JSRT_Dbg("JS_NewRuntime...");
  rt->rt = JS_NewRuntime();
  JSRT_Dbg("JS_NewRuntime=%p", (void*)rt->rt);
  if (rt->rt == NULL) {
    fprintf(stderr, "Error: JS_NewRuntime() failed (out of memory)\n");
    fflush(stderr);
    free(rt);
    return NULL;
  }
  JS_SetRuntimeOpaque(rt->rt, rt);
  /* Production safety: bound the JS heap when the host asks for it
     (JSRT_MAX_HEAP_MB). Unset/0 keeps the engine default (unlimited), so
     existing embedders keep their current behaviour. */
  JSRT_RuntimeApplyMemoryLimitFromEnv(rt);
  JS_SetHostPromiseRejectionTracker(rt->rt, jsrt_promise_rejection_tracker, NULL);
  /* QuickJS-Turbo(NG): 让 JS_NewClassID 兼容层拿到真实 rt 分配 class_id */
  jsrt_compat_set_runtime(rt->rt);
  /* Process-wide refcounted SharedArrayBuffer allocator (cross-runtime/worker). */
  jsrt_sab_setup(rt->rt);

  JSRT_Dbg("JS_NewContext...");
  rt->ctx = JS_NewContext(rt->rt);
  JSRT_Dbg("JS_NewContext=%p", (void*)rt->ctx);
  if (rt->ctx == NULL) {
    fprintf(stderr, "Error: JS_NewContext() failed (out of memory)\n");
    fflush(stderr);
    JS_FreeRuntime(rt->rt);
    free(rt);
    return NULL;
  }
  JS_SetContextOpaque(rt->ctx, rt);

  rt->global = JS_GetGlobalObject(rt->ctx);
  rt->dispose_values_capacity = 16;
  rt->dispose_values_length = 0;
  rt->dispose_values = malloc(rt->dispose_values_capacity * sizeof(JSValue));

  // Deferred unhandled-rejection park starts empty (Node semantics).
  rt->rejection_park_head = NULL;

  // Align Node.js global alias
  JSValue global_alias = JS_DupValue(rt->ctx, rt->global);
  if (JS_DefinePropertyValueStr(rt->ctx, rt->global, "global", global_alias, JS_PROP_C_W_E) < 0) {
    JSRT_Debug("Failed to define global alias");
  } else {
    JSRT_Debug("Defined global alias successfully");
  }

  rt->exception_values_capacity = 16;
  rt->exception_values_length = 0;
  rt->exception_values = malloc(rt->exception_values_capacity * sizeof(JSValue));

  rt->uv_loop = malloc(sizeof(uv_loop_t));
  // Set the libuv thread pool size before uv_loop_init. The default is 4,
  // which is too small for concurrent HTTPS fetches (each offloaded to a
  // worker thread via uv_queue_work). 32 allows up to 32 concurrent SSL
  // operations, supporting aggregate search across many sources simultaneously.
  // This must be set before any uv loop/threadpool initialization.
  setenv("UV_THREADPOOL_SIZE", "32", 0);  // 0 = don't overwrite if already set
  uv_loop_init(rt->uv_loop);
  rt->uv_loop->data = rt;

  // Per-runtime timer registry (see std/timer.c); IDs start at 1 per HTML spec.
  rt->timers_head = NULL;
  rt->next_timer_id = 1;

  rt->compact_node_mode = false;

  // Initialize protocol registry for new module system
  jsrt_init_protocol_handlers();

  // Register default protocol handlers (file://, data:)
  // Per Node.js standard module system, only file:, node:, and data: URL schemes
  // are supported. assets:// is NOT a standard Node.js protocol - it is handled
  // in the JS layer by converting to absolute file paths.
  jsrt_file_handler_init();
  jsrt_data_handler_init();

  // Per-runtime builtin module cache (must be per-runtime for workers).
  jsrt_node_modules_cache_init(rt->ctx);

  // Create and initialize new module loader
  rt->module_loader = jsrt_module_loader_create(rt->ctx);
  if (!rt->module_loader) {
    JSRT_Debug("Failed to create module loader");
  }

  // Initialize source map cache (16 buckets default)
  rt->source_map_cache = jsrt_source_map_cache_init(rt->ctx, 16);
  if (!rt->source_map_cache) {
    JSRT_Debug("Failed to create source map cache");
  }

  // Initialize error stack integration with source maps
  if (rt->source_map_cache) {
    if (!jsrt_error_stack_init(rt->ctx, rt->source_map_cache)) {
      JSRT_Debug("Failed to initialize error stack integration");
    }
  }

  // Initialize compilation cache (disabled by default)
  rt->compile_cache = jsrt_compile_cache_init(rt->ctx);
  if (!rt->compile_cache) {
    JSRT_Debug("Failed to create compilation cache");
  }

  // Initialize module hook registry
  rt->hook_registry = jsrt_hook_registry_init(rt->ctx);
  if (!rt->hook_registry) {
    JSRT_Debug("Failed to create module hook registry");
  }

  JSRT_Dbg("std modules...");
  JSRT_RuntimeSetupStdConsole(rt);
  JSRT_RuntimeSetupStdTimer(rt);
  JSRT_RuntimeSetupStdEncoding(rt);
  JSRT_RuntimeSetupStdBase64(rt);
  JSRT_RuntimeSetupStdPerformance(rt);
  JSRT_RuntimeSetupStdEvent(rt);
  JSRT_RuntimeSetupStdAbort(rt);
  JSRT_RuntimeSetupStdURL(rt);
  JSRT_RuntimeSetupStdDOM(rt);
  JSRT_RuntimeSetupStdClone(rt);
  JSRT_RuntimeSetupStdMicrotask(rt);  // Add queueMicrotask for WinterCG compliance
  JSRT_RuntimeSetupNavigator(rt);     // Add navigator for WinterTC compliance
  JSRT_RuntimeSetupStdStreams(rt);
  JSRT_RuntimeSetupStdBlob(rt);
  JSRT_RuntimeSetupStdFormData(rt);
  JSRT_Dbg("http fetch...");
  JSRT_RuntimeSetupHttpFetch(rt);
  jsrt_ensure_fetch_prototypes(rt);
  JSRT_Dbg("websocket...");
  JSRT_RuntimeSetupWebSocket(rt);
  JSRT_Dbg("crypto...");
  JSRT_RuntimeSetupStdCrypto(rt);
  JSRT_Dbg("ffi...");
  JSRT_RuntimeSetupStdFFI(rt);
  JSRT_Dbg("process...");
  JSRT_RuntimeSetupStdProcess(rt);
  JSRT_Dbg("wasm...");
  JSRT_RuntimeSetupStdWebAssembly(rt);
  JSRT_Dbg("std module init...");
  JSRT_StdModuleInit(rt);
  JSRT_Dbg("std cjs init...");
  JSRT_StdCommonJSInit(rt);

  // Initialize Node.js globals for compatibility
  JSRT_Dbg("node globals...");
  JSRT_RuntimeSetupNodeGlobals(rt);

  // Setup Error.stack line number fix for CommonJS modules
  JSRT_Dbg("error stack fix...");
  jsrt_setup_error_stack_fix(rt);

  // NOTE: The QuickJS-Turbo string-key atom bug (obj[s.charAt(0)] returning
  // undefined for single-character numeric keys) is fixed at the engine level
  // by upstream patch 0004, compiled into libqjs.a. The atomless string-key
  // fast path stays enabled; no kill switch and no JS-layer patching is used.

  JSRT_Dbg("runtime ready");
  return rt;
}

void JSRT_RuntimeSetMemoryLimit(JSRT_Runtime* rt, size_t limit_bytes) {
  if (!rt || !rt->rt)
    return;
  /* 0 means "no limit" for the engine. */
  JS_SetMemoryLimit(rt->rt, limit_bytes);
}

size_t JSRT_RuntimeApplyMemoryLimitFromEnv(JSRT_Runtime* rt) {
  if (!rt || !rt->rt)
    return 0;

  const char* env = getenv("JSRT_MAX_HEAP_MB");
  if (!env || !env[0])
    return 0;

  char* end = NULL;
  unsigned long long mb = strtoull(env, &end, 10);
  /* Reject malformed values ("abc", "12x", negative) instead of silently
     falling back to an unlimited heap. */
  if (!end || end == env || *end != '\0' || mb == 0)
    return 0;

  /* Overflow check: mb * 1MiB must fit in size_t. Without this a huge
     environment value wraps around and installs a far smaller heap limit
     than requested, which turns into a spurious OOM later on. */
  const unsigned long long max_mb = (unsigned long long)(SIZE_MAX / (1024u * 1024u));
  if (mb > max_mb) {
    JSRT_Debug("JSRT_MAX_HEAP_MB=%llu is too large, ignoring", mb);
    return 0;
  }
  size_t limit = (size_t)mb * 1024u * 1024u;
  JS_SetMemoryLimit(rt->rt, limit);
  JSRT_Debug("JS heap limit set to %llu MiB", mb);
  return limit;
}

void JSRT_RuntimeFree(JSRT_Runtime* rt) {
  // Free JavaScript objects first to trigger finalizers while loop is still alive
  JSRT_RuntimeFreeDisposeValues(rt);
  JSRT_RuntimeFreeExceptionValues(rt);
  JSRT_RuntimeFreeRejectionList(rt);

  // Cleanup old module system (still needed for compatibility)
  JSRT_StdModuleCleanup(rt->ctx);

  // Cleanup new module loader
  if (rt->module_loader) {
    jsrt_module_loader_free(rt->module_loader);
    rt->module_loader = NULL;
  }

  // Cleanup source map cache
  if (rt->source_map_cache) {
    jsrt_source_map_cache_free(rt->rt, rt->source_map_cache);
    rt->source_map_cache = NULL;
  }

  if (rt->compile_cache) {
    jsrt_compile_cache_free(rt->compile_cache);
    rt->compile_cache = NULL;
  }

  // Cleanup module hook registry
  if (rt->hook_registry) {
    jsrt_hook_registry_free(rt->hook_registry);
    rt->hook_registry = NULL;
  }

  // Cleanup protocol registry
  jsrt_cleanup_protocol_handlers();

  // Cleanup FFI module
  JSRT_RuntimeCleanupStdFFI(rt->ctx);

  // Detach every global root before tearing down the runtime. quickjs requires
  // the embedder to drop its roots first: JS_FreeRuntime only reclaims objects
  // whose refcount reached 0, and rt->global is still referenced by ctx, so the
  // global object (and everything hanging off it: the std streams, navigator,
  // the registered builtin constructors/prototypes) would otherwise survive
  // until process exit as an arena leak.  Doing it here also runs the stream
  // finalizers while the uv loop is still alive, so they can close their handles.
  jsrt_process_cleanup(rt->ctx);  // frees static g_process_module + signal/event state
  // nextTick entries hold JSValue refs in a global C array; QuickJS GC cannot
  // see them, so release any leftovers explicitly while the runtime is alive.
  jsrt_process_node_cleanup(rt->rt);
  jsrt_process_state_free(rt->ctx);
  // Release this runtime's cached builtin module objects while ctx is valid.
  jsrt_node_modules_cache_cleanup(rt->ctx);
  // Join and release all live worker threads before GC: their WorkerState holds
  // C-side JS refs (worker_obj) that GC cannot see, and their parent async
  // handles must be uv_close'd while the loop is still alive.
  jsrt_worker_threads_cleanup(rt->ctx);
  jsrt_worker_recovery_free(rt->ctx);
  // Free the DNS resolution cache (C data only; safe after JS teardown).
  if (rt->dns_cache) {
    jsrt_dns_cache_free((JSRT_DnsCache*)rt->dns_cache);
    rt->dns_cache = NULL;
  }
  {
    JSPropertyEnum* props = NULL;
    uint32_t count = 0;
    if (JS_GetOwnPropertyNames(rt->ctx, &props, &count, rt->global,
                               JS_GPN_STRING_MASK | JS_GPN_SYMBOL_MASK) == 0) {
      for (uint32_t i = 0; i < count; i++) {
        JS_DeleteProperty(rt->ctx, rt->global, props[i].atom, 0);
      }
      js_free(rt->ctx, props);
    }
    JS_RunGC(rt->rt);  // reclaim now-unreachable objects + fire their finalizers
  }
  JSRT_RuntimeFreeValue(rt, rt->global);
  rt->global = JS_UNDEFINED;

  // Run GC to trigger finalizers while loop is still active
  // Finalizers will close their handles via uv_close()
  JS_RunGC(rt->rt);

  // Run the loop to process all close callbacks from finalizers
  // This must happen before uv_walk to avoid accessing freed memory
  uv_run(rt->uv_loop, UV_RUN_DEFAULT);

  // Now close any remaining handles that weren't managed by finalizers
  // (timers, async handles, etc.)
  JSRT_Debug("Active handles before uv_walk:");
  jsrt_debug_dump_handles(rt->uv_loop);

  uv_walk(rt->uv_loop, JSRT_RuntimeCloseWalkCallback, NULL);

  // Run the loop until it's completely idle
  // UV_RUN_DEFAULT will process all pending events and return when there's nothing left
  uv_run(rt->uv_loop, UV_RUN_DEFAULT);

  JSRT_Debug("Active handles after final uv_run:");
  jsrt_debug_dump_handles(rt->uv_loop);

  int result = uv_loop_close(rt->uv_loop);
  if (result != 0) {
    // Loop couldn't close cleanly - there are handles still closing
    // This can happen with unreferenced handles that have pending close callbacks
    // It's safe to ignore this and free the loop anyway
    JSRT_Debug("uv_loop_close failed (handles still closing): %s", uv_strerror(result));
  }

  free(rt->uv_loop);

  // Clean up deferred net module structs after loop is closed
  jsrt_net_cleanup_deferred(rt);

  // Clean up deferred VM child contexts after loop is closed
  js_vm_cleanup_deferred(rt);

  JS_FreeContext(rt->ctx);
  rt->ctx = NULL;
  JS_FreeRuntime(rt->rt);
  rt->rt = NULL;
  free(rt);
}

JSRT_EvalResult JSRT_EvalResultDefault() {
  JSRT_EvalResult res;
  res.rt = NULL;
  res.is_error = false;
  res.error = NULL;
  res.error_length = 0;
  res.value = JS_UNDEFINED;
  return res;
}

void JSRT_EvalResultFree(JSRT_EvalResult* res) {
  if (res->error != NULL) {
    free(res->error);
    res->error = NULL;
    res->error_length = 0;
    res->is_error = false;
  }
  if (res->rt != NULL) {
    JSRT_RuntimeFreeValue(res->rt, res->value);
    res->value = JS_UNDEFINED;
    res->rt = NULL;
  }
}

static bool jsrt_append_str(char** buf, size_t* capacity, size_t* length, const char* text) {
  if (!text)
    text = "";
  size_t add = strlen(text);
  if (*length + add + 1 > *capacity) {
    size_t new_capacity = *capacity ? *capacity : 128;
    while (new_capacity < *length + add + 1) {
      new_capacity *= 2;
    }
    char* new_buf = realloc(*buf, new_capacity);
    if (!new_buf)
      return false;
    *buf = new_buf;
    *capacity = new_capacity;
  }
  memcpy(*buf + *length, text, add);
  *length += add;
  (*buf)[*length] = '\0';
  return true;
}

static bool jsrt_append_char(char** buf, size_t* capacity, size_t* length, char c) {
  char tmp[2] = {c, '\0'};
  return jsrt_append_str(buf, capacity, length, tmp);
}

char* JSRT_RuntimeGetExceptionString(JSRT_Runtime* rt, JSValue e) {
  const char* error = NULL;
  bool error_needs_free_cstring = true;  // Track if error came from JS_ToCString

  // Handle special case where exception is an uninitialized value
  // This can happen with ES module loading errors
  if (JS_IsUninitialized(e)) {
    // Must be heap-allocated: every caller frees the returned string.
    return strdup("Uninitialized exception");
  }
  // First try to get the 'message' property if it's an Error object
  else if (JS_IsObject(e)) {
    JSValue message_val = JS_GetPropertyStr(rt->ctx, e, "message");
    if (JS_IsString(message_val)) {
      error = JS_ToCString(rt->ctx, message_val);
    }
    JS_FreeValue(rt->ctx, message_val);
  }

  // Fallback to JS_ToCString
  if (!error) {
    error = JS_ToCString(rt->ctx, e);
    // If JS_ToCString returns "[unsupported type]", replace with better message
    if (error && strcmp(error, "[unsupported type]") == 0) {
      char str[2048];
      snprintf(str, sizeof(str), "Error: Exception object has unsupported type");
      JS_FreeCString(rt->ctx, error);
      return strdup(str);
    }
  }

  char str[2048];

  bool handled_module_not_found = false;
  char* module_str = NULL;
  size_t module_cap = 0;
  size_t module_len = 0;

  JSValue code_val = JS_GetPropertyStr(rt->ctx, e, "code");
  if (JS_IsString(code_val)) {
    const char* code = JS_ToCString(rt->ctx, code_val);
    if (code && strcmp(code, "MODULE_NOT_FOUND") == 0) {
      JSValue require_stack_val = JS_GetPropertyStr(rt->ctx, e, "requireStack");
      uint32_t require_len = 0;
      bool has_require_stack = false;
      if (!JS_IsUndefined(require_stack_val) && !JS_IsNull(require_stack_val)) {
        JSValue len_val = JS_GetPropertyStr(rt->ctx, require_stack_val, "length");
        if (!JS_IsException(len_val)) {
          if (JS_ToUint32(rt->ctx, &require_len, len_val) >= 0) {
            has_require_stack = require_len > 0;
          }
        }
        JS_FreeValue(rt->ctx, len_val);
      }

      char** entries = NULL;
      if (has_require_stack) {
        entries = calloc(require_len, sizeof(char*));
        if (!entries) {
          require_len = 0;
          has_require_stack = false;
        }
      }

      if (has_require_stack) {
        for (uint32_t i = 0; i < require_len; i++) {
          JSValue item = JS_GetPropertyUint32(rt->ctx, require_stack_val, i);
          if (JS_IsString(item)) {
            const char* entry = JS_ToCString(rt->ctx, item);
            entries[i] = entry ? strdup(entry) : NULL;
            JS_FreeCString(rt->ctx, entry);
          }
          JS_FreeValue(rt->ctx, item);
          if (!entries[i]) {
            entries[i] = strdup("<unknown>");
          }
        }
      }

      const char* error_line = error ? error : "Error";
      handled_module_not_found = jsrt_append_str(&module_str, &module_cap, &module_len, error_line);

      if (handled_module_not_found && has_require_stack) {
        handled_module_not_found =
            handled_module_not_found && jsrt_append_str(&module_str, &module_cap, &module_len, "\nRequire stack:\n");
        for (uint32_t i = 0; handled_module_not_found && i < require_len; i++) {
          handled_module_not_found =
              jsrt_append_str(&module_str, &module_cap, &module_len, "- ") &&
              jsrt_append_str(&module_str, &module_cap, &module_len, entries[i] ? entries[i] : "<unknown>") &&
              jsrt_append_char(&module_str, &module_cap, &module_len, '\n');
        }
      }

      if (handled_module_not_found) {
        if (has_require_stack) {
          handled_module_not_found = jsrt_append_str(&module_str, &module_cap, &module_len,
                                                     "\n{\n  code: 'MODULE_NOT_FOUND',\n  requireStack: [ ");
          for (uint32_t i = 0; handled_module_not_found && i < require_len; i++) {
            if (i > 0)
              handled_module_not_found =
                  handled_module_not_found && jsrt_append_str(&module_str, &module_cap, &module_len, ", ");
            handled_module_not_found =
                handled_module_not_found && jsrt_append_char(&module_str, &module_cap, &module_len, '\'') &&
                jsrt_append_str(&module_str, &module_cap, &module_len, entries[i] ? entries[i] : "<unknown>") &&
                jsrt_append_char(&module_str, &module_cap, &module_len, '\'');
          }
          if (handled_module_not_found) {
            handled_module_not_found = jsrt_append_str(&module_str, &module_cap, &module_len, " ]\n}\n");
          }
        } else {
          handled_module_not_found = jsrt_append_str(&module_str, &module_cap, &module_len,
                                                     "\n{\n  code: 'MODULE_NOT_FOUND',\n  requireStack: []\n}\n");
        }
      }

      if (!handled_module_not_found && module_str) {
        free(module_str);
        module_str = NULL;
      }

      if (entries) {
        for (uint32_t i = 0; i < require_len; i++) {
          free(entries[i]);
        }
        free(entries);
      }

      JS_FreeValue(rt->ctx, require_stack_val);
    }
    JS_FreeCString(rt->ctx, code);
  }
  JS_FreeValue(rt->ctx, code_val);

  if (handled_module_not_found && module_str) {
    JS_FreeCString(rt->ctx, error);
    JSRT_Debug("get exception string: str=%s", module_str);
    return module_str;
  }

  JSValue stack_val = JS_GetPropertyStr(rt->ctx, e, "stack");
  if (JS_IsString(stack_val)) {
    const char* stack = JS_ToCString(rt->ctx, stack_val);
    if (stack) {
      if (error) {
        size_t error_len = strlen(error);
        if (error_len > 0 && strncmp(stack, error, error_len) == 0 &&
            (stack[error_len] == '\n' || stack[error_len] == '\0')) {
          snprintf(str, sizeof(str), "%s", stack);
        } else {
          snprintf(str, sizeof(str), "%s\n%s", error, stack);
        }
      } else {
        snprintf(str, sizeof(str), "%s", stack);
      }
    } else {
      snprintf(str, sizeof(str), "%s", error ? error : "");
    }
    JS_FreeCString(rt->ctx, stack);
  } else {
    snprintf(str, sizeof(str), "%s", error ? error : "");
  }

  JS_FreeCString(rt->ctx, error);
  JSRT_RuntimeFreeValue(rt, stack_val);

  JSRT_Debug("get exception string: str=%s", str);
  return strdup(str);
}

JSRT_EvalResult JSRT_RuntimeEval(JSRT_Runtime* rt, const char* filename, const char* code, size_t length) {
  JSRT_EvalResult result;
  result.rt = rt;
  result.is_error = false;
  result.error = NULL;
  result.error_length = 0;

  bool is_module = JSRT_PathHasSuffix(filename, ".mjs") || JS_DetectModule((const char*)code, length);
  int eval_flags = is_module ? JS_EVAL_TYPE_MODULE : JS_EVAL_TYPE_GLOBAL;
  JSRT_Dbg("eval: is_module=%d flags=%d", is_module, eval_flags);

  // JSRT_Debug("eval: filename=%s module=%d code=\n%s", filename, is_module, code);

  if (is_module) {
    // For ES modules: compile first, set up import.meta, then evaluate
    JSRT_Dbg("compiling module...");
    JSValue compiled = JS_Eval(rt->ctx, code, length, filename,
                               JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    JSRT_Dbg("compiled=%p exception=%d", (void*)JS_VALUE_GET_PTR(compiled), JS_IsException(compiled));
    if (JS_IsException(compiled)) {
      result.value = compiled;
      result.is_error = true;
      JSValue e = JS_GetException(rt->ctx);
      result.error = JSRT_RuntimeGetExceptionString(rt, e);
      result.error_length = strlen(result.error);
      JSRT_RuntimeFreeValue(rt, e);
      return result;
    }

    // Set up import.meta for the main module
    JSRT_Dbg("import.meta setup...");
    JSModuleDef* m = JS_VALUE_GET_PTR(compiled);
    JSValue meta_obj = JS_GetImportMeta(rt->ctx, m);
    JSRT_Dbg("meta_obj=%p", (void*)JS_VALUE_GET_PTR(meta_obj));
    if (!JS_IsUndefined(meta_obj)) {
      // Build file:// URL from filename
      char* abs_path = NULL;
      if (filename[0] == '/') {
        abs_path = strdup(filename);
      } else {
        char cwd[4096];
        if (getcwd(cwd, sizeof(cwd))) {
          abs_path = malloc(strlen(cwd) + strlen(filename) + 2);
          snprintf(abs_path, strlen(cwd) + strlen(filename) + 2, "%s/%s", cwd, filename);
        }
      }
      if (abs_path) {
        // Simple URL encoding: just prefix with file://
        char* url = malloc(strlen(abs_path) + 8);
        snprintf(url, strlen(abs_path) + 8, "file://%s", abs_path);
        JS_SetPropertyStr(rt->ctx, meta_obj, "url", JS_NewString(rt->ctx, url));
        free(url);
      }

      /*
       * import.meta.resolve(specifier)
       *
       * The standard ESM surface includes it. Only import.meta.url was
       * provided here, so import.meta.resolve was undefined in the entry
       * module (the path the CLI and the runtime evaluator take).
       */
      {
        JSRT_ModuleLoader* loader = rt->module_loader;
        if (loader) {
          /*
           * The base for relative specifiers has to be the module's own
           * directory, so an absolute path is required here: a relative
           * filename would resolve "./x" against the current directory
           * instead of against the module.
           */
          char* base = abs_path ? strdup(abs_path) : NULL;
          if (!base) {
            char cwd[4096];
            if (getcwd(cwd, sizeof(cwd))) {
              base = malloc(strlen(cwd) + strlen(filename) + 2);
              if (base) {
                snprintf(base, strlen(cwd) + strlen(filename) + 2, "%s/%s", cwd, filename);
              }
            }
          }
          if (base) {
            JSValue resolve_func = jsrt_create_import_meta_resolve(rt->ctx, loader, base);
            if (!JS_IsException(resolve_func)) {
              JS_SetPropertyStr(rt->ctx, meta_obj, "resolve", resolve_func);
            } else {
              JS_FreeValue(rt->ctx, resolve_func);
            }
            free(base);
          }
        }
      }

      JS_FreeValue(rt->ctx, meta_obj);
      free(abs_path);
    }

    // Evaluate the compiled module
    JSRT_Dbg("JS_EvalFunction...");
    result.value = JS_EvalFunction(rt->ctx, compiled);
    JSRT_Dbg("JS_EvalFunction done");
  } else {
    JSRT_Dbg("JS_Eval global...");
    result.value = JS_Eval(rt->ctx, code, length, filename, eval_flags);
    JSRT_Dbg("JS_Eval global done");
  }

  // For ES modules, we need to ensure the module code executes properly
  if (is_module && !JS_IsException(result.value)) {
    // ES modules may have top-level await (TLA) in themselves or in
    // dependencies. JS_EvalFunction returns a Promise when TLA is present.
    // We do NOT run pending jobs here - that is handled by
    // JSRT_RuntimeAwaitEvalResult which can also run the libuv event loop
    // for async I/O (e.g. await import() needs file I/O).
    JSRT_Debug("ES module evaluation - deferring to JSRT_RuntimeAwaitEvalResult");
  }

  if (JS_IsException(result.value)) {
    result.is_error = true;
    JSValue e = JS_GetException(result.rt->ctx);
    result.error = JSRT_RuntimeGetExceptionString(rt, e);
    result.error_length = strlen(result.error);
    JSRT_RuntimeFreeValue(rt, e);
  }

  return result;
}

JSRT_EvalResult JSRT_RuntimeAwaitEvalResult(JSRT_Runtime* rt, JSRT_EvalResult* res) {
  JSRT_EvalResult new_result = JSRT_EvalResultDefault();
  new_result.rt = rt;

  /* Following the txiki.js pattern (TJS_EvalModuleContent + TJS_Run):
   *
   * For modules with TLA, JS_EvalFunction returns a Promise. We do NOT try
   * to synchronously await it here - instead, we let JSRT_RuntimeRun's event
   * loop drain microtasks and process I/O until the Promise settles naturally.
   * This mirrors txiki.js where TJS_EvalModuleContent just calls
   * JS_EvalFunction and TJS_Run handles the rest via the uv loop.
   *
   * We attach a then/catch handler solely to surface unhandled TLA rejections
   * as errors (so the process doesn't silently hang on a rejected module).
   */

  /* Use the engine brand check instead of probing a "then" property: JS_EvalFunction
   * returns a native Promise only for TLA modules. A plain module exporting a
   * function named `then` would otherwise be misdetected as a Promise. */
  int is_promise = JS_IsPromise(res->value);

  if (is_promise) {
    /* Attach then/catch handlers to track TLA resolution and surface errors.
     * The catch handler prints detailed error info because QuickJS may reject
     * with plain objects (not Error instances) that console.error can't
     * introspect by default. */
    const char* tracker_code =
      "(function(p) {"
      "  var logErr = function(e) {"
      "    var parts = ['Unhandled TLA rejection:'];"
      "    if (e === null || e === undefined) {"
      "      parts.push(String(e));"
      "    } else if (typeof e === 'object') {"
      "      parts.push('type=' + (e.constructor && e.constructor.name || 'Object'));"
      "      if (e.message) parts.push('message=' + e.message);"
      "      if (e.name) parts.push('name=' + e.name);"
      "      if (e.code) parts.push('code=' + e.code);"
      "      if (e.category) parts.push('category=' + e.category);"
      "      if (e.stack) parts.push('stack=' + e.stack);"
      "      /* Try to enumerate own properties for plain objects */"
      "      try {"
      "        var keys = Object.keys(e);"
      "        if (keys.length > 0) parts.push('keys=[' + keys.join(',') + ']');"
      "        var json = JSON.stringify(e);"
      "        if (json && json !== '{}') parts.push('json=' + json);"
      "      } catch(ex) {}"
      "      if (parts.length === 1) parts.push('[empty object]');"
      "    } else {"
      "      parts.push(String(e));"
      "    }"
      "    console.error(parts.join(' '));"
      "  };"
      "  p.then(function(v) {"
      "    /* resolved: nothing to report */"
      "  }, logErr);"
      "})";
    JSValue tracker_fn = JS_Eval(rt->ctx, tracker_code, strlen(tracker_code),
                                 "<tla-tracker>", JS_EVAL_TYPE_GLOBAL);
    if (!JS_IsException(tracker_fn)) {
      JSValue arg = res->value;
      JS_Call(rt->ctx, tracker_fn, JS_UNDEFINED, 1, &arg);
    }
    JS_FreeValue(rt->ctx, tracker_fn);
  }

  new_result.value = res->value;
  res->value = JS_UNDEFINED;
  return new_result;
}

bool JSRT_RuntimeRun(JSRT_Runtime* rt) {
  for (;;) {
    // Drain nextTick callbacks and microtasks BEFORE processing I/O events.
    // In Node.js, nextTick has higher priority than timers and I/O callbacks.
    // This must happen before uv_run to maintain correct event loop semantics.
    // Following txiki.js tjs__execute_jobs pattern: drain ALL pending jobs
    // in a tight loop until none remain.
    while (jsrt_process_has_next_tick(rt->ctx) || JS_IsJobPending(rt->rt)) {
      if (!JSRT_RuntimeRunTicket(rt)) {
        return false;
      }
    }

    // All JS jobs are drained, now block for I/O. There is no pending JS work
    // here (the while above drained everything), so UV_RUN_ONCE is always the
    // correct mode; the old has_pending/UV_RUN_NOWAIT branch was dead code.
    int ret = uv_run(rt->uv_loop, UV_RUN_ONCE);
    if (ret < 0) {
      JSRT_Debug("uv_run error: ret=%d", ret);
      return false;
    }

    // Process any JS jobs that were queued during I/O callbacks
    if (!JSRT_RuntimeRunTicket(rt)) {
      return false;
    }

    if (!JSRT_RuntimeProcessUnhandledExceptionValues(rt)) {
      return false;
    }

    // Check if we still have work to do
    if (JS_IsJobPending(rt->rt) || jsrt_process_has_next_tick(rt->ctx)) {
      continue;
    }

    if (uv_loop_alive(rt->uv_loop)) {
      // If there are still active handles (e.g., listening servers, timers),
      // continue the loop to process more I/O events and microtasks
      continue;
    }

    // No more work to do
    break;
  }

  /*
   * The event loop drained normally: emit 'exit' with the process exit code.
   *
   * Node always emits 'exit' when the process terminates, whatever the
   * reason. jsrt only emitted it from process.exit() (an explicit call),
   * so a script that simply ran to completion never saw its 'exit'
   * listeners run - which breaks cleanup code, flushing and exit-code
   * bookkeeping.
   *
   * The event is emitted here, at the end of JSRT_RuntimeRun(), so every
   * entry point (file, stdin, eval, REPL) gets it.
   */
  {
    int exit_code = jsrt_process_get_exit_code_internal(rt->ctx);
    jsrt_process_emit_exit(rt->ctx, exit_code);
    /* An 'exit' listener may itself raise an unhandled exception, which sets
     * the exit code to 1. Re-read it AFTER the event so the failing exit
     * listener is reflected in the process status. */
    exit_code = jsrt_process_get_exit_code_internal(rt->ctx);
    rt->exit_code = exit_code;
  }

  // 'exit' listeners run after the loop drains, so any exception they throw
  // (or an uncaughtException they route) is parked in exception_values
  // AFTER the per-iteration JSRT_RuntimeProcessUnhandledExceptionValues
  // above already ran. Print the deferred values now so they are not
  // silently dropped when the loop has already exited. Rejections parked by
  // exit listeners get their final checkpoint flush here as well.
  JSRT_RuntimeFlushRejections(rt);
  (void)JSRT_RuntimeProcessUnhandledExceptionValues(rt);

  return true;
}

int JSRT_RuntimeGetExitCode(JSRT_Runtime* rt) {
  return rt ? rt->exit_code : 0;
}

bool JSRT_RuntimeRunTicket(JSRT_Runtime* rt) {
  /* One Node.js microtask checkpoint, in standard order:
   *   1) drain the entire nextTick queue (including nextTicks enqueued by
   *      nextTick callbacks) before any Promise job;
   *   2) drain the whole Promise/microtask job queue as a single batch.
   * nextTicks enqueued from within a job are handled by the next checkpoint,
   * matching Node (a Promise reaction doesn't preempt the current job batch). */
  while (jsrt_process_has_next_tick(rt->ctx)) {
    jsrt_process_execute_next_tick(rt->ctx);
  }

  JSContext* ctx1 = NULL;
  int status;
  while ((status = JS_ExecutePendingJob(JS_GetRuntime(rt->ctx), &ctx1)) > 0) {
    /* keep draining the job batch */
  }
  // JSRT_Debug("runtime execute pending job: status=%d", status);
  if (status < 0) {
    /* 异常属于 JS_ExecutePendingJob 返回的 ctx1（可能是 VM 子上下文），
     * 必须用同一个 ctx 取异常并释放，否则取错 context 导致异常丢失/泄漏。 */
    JSContext* err_ctx = ctx1 ? ctx1 : rt->ctx;
    JSValue e = JS_GetException(err_ctx);
    // A throw from a microtask job is an uncaught exception in Node: give
    // process.uncaughtException listeners a chance to handle it before the
    // default print-and-abort path.
    bool handled = jsrt_process_emit_uncaught_exception(err_ctx, e);
    if (handled) {
      /* Node semantics: an uncaughtException handler that returns normally
       * keeps the process alive - the event loop must continue. */
      JS_FreeValue(err_ctx, e);
      /* Jobs may still be parked by this failing job; flush before bailing
       * out of this ticket so parked rejections surface on error paths too. */
      JSRT_RuntimeFlushRejections(rt);
      return true;
    }
    /* Nobody handled it: park the value on the runtime so the deferred
     * print path (JSRT_RuntimeProcessUnhandledExceptionValues) reports it
     * exactly once, with the same format the timer/immediate paths use. */
    JSRT_Runtime* rt2 = (JSRT_Runtime*)JS_GetRuntimeOpaque(JS_GetRuntime(err_ctx));
    if (rt2) {
      JSRT_RuntimeAddExceptionValue(rt2, e);
    } else {
      js_std_dump_error_value(err_ctx, e);
      JS_FreeValue(err_ctx, e);
    }
    /* Node exits with code 1 when an uncaught exception was not handled. */
    jsrt_process_set_exit_code_internal(err_ctx, 1);
    /* The unhandled exception is reported through the deferred print path;
     * the loop keeps running so later work still executes. */
    JSRT_RuntimeFlushRejections(rt);
    return true;
  }

  /* Node.js microtask checkpoint for unhandled rejections: all handlers
   * scheduled by this tick's jobs have now been registered, so anything
   * still parked from the tracker is genuinely unhandled. */
  JSRT_RuntimeFlushRejections(rt);

  return true;
}

void JSRT_RuntimeAddDisposeValue(JSRT_Runtime* rt, JSValue value) {
  if (rt->dispose_values_length == rt->dispose_values_capacity) {
    rt->dispose_values_capacity *= 2;
    void* grown = realloc(rt->dispose_values, rt->dispose_values_capacity * sizeof(JSValue));
    if (!grown) {
      rt->dispose_values_capacity /= 2;  // restore: the grow failed, keep the old capacity
      JSRT_Debug("add dispose value: OOM, dropping value (len=%zu)", rt->dispose_values_length);
      // Nothing can be written; release this reference on the engine side so the
      // value is not leaked even though it could not be parked.
      JSRT_RuntimeFreeValue(rt, value);
      return;
    }
    rt->dispose_values = grown;
  }
  rt->dispose_values[rt->dispose_values_length] = value;
  rt->dispose_values_length++;
  JSRT_Debug("add dispose value: value=%p", &value);
}

void JSRT_RuntimeFreeDisposeValues(JSRT_Runtime* rt) {
  for (size_t i = 0; i < rt->dispose_values_length; i++) {
    JSRT_Debug("free dispose value: value=%p", &rt->dispose_values[i]);
    JSRT_RuntimeFreeValue(rt, rt->dispose_values[i]);
  }
  free(rt->dispose_values);
  rt->dispose_values = NULL;
  rt->dispose_values_capacity = 0;
  rt->dispose_values_length = 0;
}

void JSRT_RuntimeAddExceptionValue(JSRT_Runtime* rt, JSValue e) {
  if (rt->exception_values_length == rt->exception_values_capacity) {
    rt->exception_values_capacity *= 2;
    void* grown = realloc(rt->exception_values, rt->exception_values_capacity * sizeof(JSValue));
    if (!grown) {
      rt->exception_values_capacity /= 2;  // restore: the grow failed, keep the old capacity
      JSRT_Debug("add exception value: OOM, dropping exception (len=%zu)", rt->exception_values_length);
      JSRT_RuntimeFreeValue(rt, e);
      return;
    }
    rt->exception_values = grown;
  }
  rt->exception_values[rt->exception_values_length] = e;
  rt->exception_values_length++;
}

void JSRT_RuntimeFreeExceptionValues(JSRT_Runtime* rt) {
  for (size_t i = 0; i < rt->exception_values_length; i++) {
    char* s = JSRT_RuntimeGetExceptionString(rt, rt->exception_values[i]);
    JSRT_Debug("free unhandled exception value: value=%p %s", &rt->exception_values[i], s);
    free(s);
    JSRT_RuntimeFreeValue(rt, rt->exception_values[i]);
  }
  free(rt->exception_values);
  rt->exception_values = NULL;
  rt->exception_values_capacity = 0;
  rt->exception_values_length = 0;
}

bool JSRT_RuntimeProcessUnhandledExceptionValues(JSRT_Runtime* rt) {
  for (size_t i = 0; i < rt->exception_values_length; i++) {
    // Deferred print for exceptions that jsrt_process_emit_uncaught_exception
    // could not hand to a handler (it reports unhandled instead of printing
    // to avoid emitting the same error twice). Print the full stack in the
    // same format the handled-uncaught path uses.
    fprintf(stderr, "Uncaught exception:\n");
    js_std_dump_error_value(rt->ctx, rt->exception_values[i]);
    JSRT_RuntimeFreeValue(rt, rt->exception_values[i]);
  }
  free(rt->exception_values);
  rt->exception_values = NULL;
  rt->exception_values_length = 0;
  rt->exception_values_capacity = 0;
  return true;
}

JSRT_CompileResult JSRT_RuntimeCompileToBytecode(JSRT_Runtime* rt, const char* filename, const char* code,
                                                 size_t length) {
  JSRT_CompileResult result = {0};

  // Detect if this is a module or script
  bool is_module = JSRT_PathHasSuffix(filename, ".mjs") || JS_DetectModule((const char*)code, length);

  // Compile the JavaScript code with appropriate type
  int eval_flags = JS_EVAL_FLAG_COMPILE_ONLY | (is_module ? JS_EVAL_TYPE_MODULE : JS_EVAL_TYPE_GLOBAL);
  JSValue val = JS_Eval(rt->ctx, code, length, filename, eval_flags);

  if (JS_IsException(val)) {
    // Get exception string
    JSValue exception = JS_GetException(rt->ctx);
    result.error = JSRT_RuntimeGetExceptionString(rt, exception);
    JS_FreeValue(rt->ctx, exception);
    return result;
  }

  // Write the compiled function to bytecode
  size_t out_buf_len;
  uint8_t* out_buf = JS_WriteObject(rt->ctx, &out_buf_len, val, JS_WRITE_OBJ_BYTECODE);
  JS_FreeValue(rt->ctx, val);

  if (!out_buf) {
    result.error = strdup("Failed to write bytecode");
    return result;
  }

  result.data = out_buf;
  result.size = out_buf_len;
  result.rt = rt->rt;  /* 用匹配引擎分配器的 js_free_rt 释放 */
  return result;
}

void JSRT_CompileResultFree(JSRT_CompileResult* result) {
  if (result->data) {
    /* JS_WriteObject 经 js_dbuf_init 走 js_realloc_rt，必须由同一 runtime 的
     * js_free_rt 释放；libc free() 在 hybrid_gc/arena 分配器下会崩溃或泄漏。 */
    if (result->rt) {
      js_free_rt(result->rt, result->data);
    } else {
      free(result->data);
    }
    result->data = NULL;
  }
  if (result->error) {
    free(result->error);
    result->error = NULL;
  }
  result->size = 0;
}
void JSRT_RuntimeSetCompactNodeMode(JSRT_Runtime* rt, bool enabled) {
  rt->compact_node_mode = enabled;
  JSRT_Debug("Compact Node.js mode: %s", enabled ? "enabled" : "disabled");
}

void JSRT_RuntimeSetCompileCacheAllowed(JSRT_Runtime* rt, bool allowed) {
  if (rt && rt->compile_cache) {
    jsrt_compile_cache_set_allowed(rt->compile_cache, allowed);
    JSRT_Debug("Compile cache allowed: %s", allowed ? "enabled" : "disabled");
  }
}

void JSRT_RuntimeGetCompileCacheStats(JSRT_Runtime* rt, uint64_t* hits, uint64_t* misses, uint64_t* writes,
                                      uint64_t* errors, uint64_t* evictions, size_t* current_size, size_t* size_limit) {
  if (rt && rt->compile_cache) {
    jsrt_compile_cache_get_stats(rt->compile_cache, hits, misses, writes, errors, evictions, current_size, size_limit);
  } else {
    if (hits)
      *hits = 0;
    if (misses)
      *misses = 0;
    if (writes)
      *writes = 0;
    if (errors)
      *errors = 0;
    if (evictions)
      *evictions = 0;
    if (current_size)
      *current_size = 0;
    if (size_limit)
      *size_limit = 0;
  }
}

void JSRT_RuntimeSetModuleHookTrace(JSRT_Runtime* rt, bool enabled) {
  if (rt && rt->hook_registry) {
    jsrt_hook_set_trace(rt->hook_registry, enabled);
    JSRT_Debug("Module hook trace: %s", enabled ? "enabled" : "disabled");
  }
}

static void jsrt_debug_handle_walker(uv_handle_t* handle, void* arg) {
#ifdef DEBUG
  (void)arg;  // Unused in release builds
  const char* type_name = uv_handle_type_name(handle->type);
  JSRT_Debug("active handle type=%s ref=%d closing=%d", type_name ? type_name : "unknown", uv_has_ref(handle),
             uv_is_closing(handle));
#else
  (void)handle;
  (void)arg;
#endif
}

static void jsrt_debug_dump_handles(uv_loop_t* loop) {
#ifdef DEBUG
  uv_walk(loop, jsrt_debug_handle_walker, NULL);
#else
  (void)loop;
#endif
}

/**
 * Setup Node.js global variables (Buffer, etc.) for compatibility
 */
void JSRT_RuntimeSetupNodeGlobals(JSRT_Runtime* rt) {
  if (!rt || !rt->ctx) {
    return;
  }

  JSRT_Debug("Setting up Node.js global variables for compatibility");

  // Make Buffer globally available like in Node.js
  JSValue buffer_module = JSRT_InitNodeBuffer(rt->ctx);
  if (!JS_IsException(buffer_module)) {
    JSValue Buffer = JS_GetPropertyStr(rt->ctx, buffer_module, "Buffer");
    if (!JS_IsException(Buffer)) {
      JS_SetPropertyStr(rt->ctx, rt->global, "Buffer", Buffer);
      JSRT_Debug("Buffer globally available");
    } else {
      JS_FreeValue(rt->ctx, Buffer);
    }
    JS_FreeValue(rt->ctx, buffer_module);
  } else {
    JS_FreeValue(rt->ctx, buffer_module);
  }

  // Make process globally available (should already be there, but ensure)
  JSValue process_val = JS_GetPropertyStr(rt->ctx, rt->global, "process");
  if (JS_IsUndefined(process_val)) {
    JSValue process_obj = jsrt_get_process_module(rt->ctx);
    if (!JS_IsException(process_obj)) {
      JS_SetPropertyStr(rt->ctx, rt->global, "process", process_obj);
      JSRT_Debug("Process globally available");
    } else {
      JS_FreeValue(rt->ctx, process_obj);
    }
  } else {
    JS_FreeValue(rt->ctx, process_val);
  }

  // Make __dirname and __filename available globally for CommonJS modules
  JS_SetPropertyStr(rt->ctx, rt->global, "__dirname", JS_NewString(rt->ctx, "."));
  JS_SetPropertyStr(rt->ctx, rt->global, "__filename", JS_NewString(rt->ctx, "__main__.js"));

  // Node v22 compatibility layer: Buffer numeric accessors + Web Stream globals.
  // Pure-JS, GC-managed; evaluated once at runtime setup. Failure is non-fatal.
  {
    JSValue compat = JS_Eval(rt->ctx, JSRT_NODE_COMPAT_JS, strlen(JSRT_NODE_COMPAT_JS),
                             "node:compat", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(compat)) {
      JS_FreeValue(rt->ctx, compat);
      JSRT_Debug("node compat layer eval failed (non-fatal)");
    } else {
      JS_FreeValue(rt->ctx, compat);
      JSRT_Debug("Node compatibility layer installed");
    }
  }

  JSRT_Debug("Node.js global variables setup complete");
}
