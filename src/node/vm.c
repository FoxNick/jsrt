#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <uv.h>
#include "../runtime.h"
#include "../util/debug.h"
#include "node_modules.h"

// ============================================================
// VM Module - Node.js standard implementation
// ============================================================
//
// Implements real context isolation using JS_NewContext(rt),
// following Node.js vm module API:
//   - createContext(sandbox[, options])
//   - isContext(object)
//   - createScript(code[, options])
//   - runInContext(code, contextifiedObject[, options])
//   - runInNewContext(code[, contextObject[, options]])
//   - runInThisContext(code[, options])
//   - Script class with runInContext/runInNewContext/runInThisContext
//   - vm.constants.DONT_CONTEXTIFY
//
// Standard options for createContext:
//   - contextName, contextOrigin, contextCodeGeneration.{strings,wasm}, microtaskMode
//
// Standard options for run methods:
//   - filename, lineOffset, columnOffset, displayErrors, timeout, breakOnSigint

// ------------------------------------------------------------
// Deferred child context freeing
// ------------------------------------------------------------
// Uses a timer with a delay instead of idle to give pending I/O
// operations (like fetch) time to complete before the context is
// freed.  When a VMContext is GC'd, its child context is queued
// here.  The timer fires after DEFERRED_FREE_DELAY_MS, freeing all
// queued contexts.  This prevents use-after-free when a child
// promise resolves after the parent proxy promise has been GC'd.
#define DEFERRED_FREE_DELAY_MS 5000

typedef struct DeferredContext {
  JSContext* ctx;
  struct DeferredContext* next;
} DeferredContext;

static DeferredContext* s_deferred_head = NULL;
static uv_timer_t* s_deferred_timer = NULL;
static bool s_deferred_timer_init_done = false;

static void js_vm_deferred_timer_cb(uv_timer_t* handle) {
  DeferredContext* node = s_deferred_head;
  s_deferred_head = NULL;
  while (node) {
    DeferredContext* next = node->next;
    // Run pending jobs for this context before freeing, so that
    // any resolved promises can be properly handled.
    JSRuntime* qjs_rt = JS_GetRuntime(node->ctx);
    int drained = 0;
    while (JS_IsJobPending(qjs_rt) && drained < 100) {
      JSContext* job_ctx;
      int status = JS_ExecutePendingJob(qjs_rt, &job_ctx);
      if (status <= 0) break;
      drained++;
    }
    JS_FreeContext(node->ctx);
    free(node);
    node = next;
  }
  uv_timer_stop(handle);
}

static void js_vm_defer_context_free(JSContext* child_ctx) {
  JSRuntime* qjs_rt = JS_GetRuntime(child_ctx);
  JSRT_Runtime* jsrt_rt = (JSRT_Runtime*)JS_GetRuntimeOpaque(qjs_rt);
  if (!jsrt_rt || !jsrt_rt->uv_loop) {
    int drained = 0;
    while (JS_IsJobPending(qjs_rt) && drained < 1000) {
      JSContext* job_ctx;
      int status = JS_ExecutePendingJob(qjs_rt, &job_ctx);
      if (status <= 0) break;
      drained++;
    }
    JS_FreeContext(child_ctx);
    return;
  }
  if (!s_deferred_timer_init_done) {
    s_deferred_timer = malloc(sizeof(uv_timer_t));
    if (!s_deferred_timer) { JS_FreeContext(child_ctx); return; }
    uv_timer_init(jsrt_rt->uv_loop, s_deferred_timer);
    s_deferred_timer_init_done = true;
  }
  DeferredContext* node = malloc(sizeof(DeferredContext));
  if (!node) { JS_FreeContext(child_ctx); return; }
  node->ctx = child_ctx;
  node->next = s_deferred_head;
  s_deferred_head = node;
  // Start the timer if it's not already running.  If it is running,
  // the new context will be picked up when the timer fires.
  if (!uv_is_active((uv_handle_t*)s_deferred_timer)) {
    uv_timer_start(s_deferred_timer, js_vm_deferred_timer_cb,
                   DEFERRED_FREE_DELAY_MS, 0);
  }
}

void js_vm_cleanup_deferred(void) {
  if (s_deferred_timer) {
    // [vm-fix] runtime cleanup 先经 uv_walk 关闭了所有 handle（含本 timer），
    // 此处若再次 uv_close 会触发 libuv 断言 `!uv__is_closing(handle)` 崩溃。
    // 只在尚未 closing 时才主动关闭；loop 此时已停，句柄内存可直接释放。
    if (!uv_is_closing((uv_handle_t*)s_deferred_timer)) {
      if (uv_is_active((uv_handle_t*)s_deferred_timer)) uv_timer_stop(s_deferred_timer);
      uv_close((uv_handle_t*)s_deferred_timer, NULL);
    }
    free(s_deferred_timer);
    s_deferred_timer = NULL;
    s_deferred_timer_init_done = false;
  }
  DeferredContext* node = s_deferred_head;
  s_deferred_head = NULL;
  while (node) {
    DeferredContext* next = node->next;
    JS_FreeContext(node->ctx);
    free(node);
    node = next;
  }
}

// ------------------------------------------------------------
// VM Context structure and class
// ------------------------------------------------------------

typedef struct {
  JSContext* child_ctx;        // Isolated child JSContext
  JSValue sandbox;             // Sandbox object in parent context (for syncing)
  bool dont_contextify;        // If true, no sandbox syncing (DONT_CONTEXTIFY)
  bool microtask_after_eval;   // If true, run microtasks after each script eval
} JSVMContext;

static JSClassID js_vm_context_class_id;
static JSClassID js_vm_cross_fn_class_id;

/* [node-standard] Node 的 vm.createContext(sandbox) 会"就地 contextify"并返回
 * sandbox 对象本身：createContext 的返回值与传入的 sandbox 是同一个对象，
 * vm.isContext(sandbox) 为 true，runInContext(sandbox) 接受它。
 * 为在返回 sandbox 的同时保留 finalizer 生命周期，把一个内部 wrapper
 * 对象（持有 JSVMContext + child_ctx）以不可枚举属性挂到 sandbox 上。
 * sandbox 存活 -> wrapper 存活 -> child_ctx 存活；sandbox 被 GC 时 wrapper
 * 一并回收，finalizer 释放 child_ctx。 */
#define JSRT_VMCTX_HIDDEN_PROP "__jsrtVMContext"

// Special symbol value for vm.constants.DONT_CONTEXTIFY
static JSValue js_vm_dont_contextify_val;

// Forward declarations
static JSValue js_vm_script_runInContext(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue js_vm_script_runInNewContext(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue js_vm_script_runInThisContext(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue js_vm_eval_in_context(JSContext* parent_ctx, JSContext* child_ctx,
                                     const char* code, const char* filename,
                                     JSValueConst sandbox, bool sync_back,
                                     bool microtask_after_eval, uint32_t timeout_ms,
                                     JSValueConst vmctx_ref);
static JSValue js_vm_transfer_value(JSContext* src_ctx, JSContext* dst_ctx, JSValueConst val);
static JSValue js_vm_transfer_value_dir(JSContext* src_ctx, JSContext* dst_ctx,
                                        JSValueConst val, bool parent_to_child,
                                        JSValueConst vmctx_ref);

// ------------------------------------------------------------
// Deep-transfer recursion guard: prevents stack-overflow (SIGSEGV) when a
// child->parent result contains circular references or deeply nested objects.
// drpy-node env/response objects commonly carry cycles (e.g. fServer, proxy
// helpers, self-referencing caches); without this guard the hand-written
// recursive deep copy in js_vm_transfer_value_dir() never terminates.
// ------------------------------------------------------------
#define JSRT_VM_TRANSFER_MAX_DEPTH 64

typedef struct {
  void** items;   // visited source-object pointers
  int count;
  int cap;
} JSVMTransferVisit;

static void js_vm_visit_push(JSVMTransferVisit* v, void* p) {
  if (v->count >= v->cap) {
    int nc = v->cap ? v->cap * 2 : 16;
    void** np = (void**)realloc(v->items, (size_t)nc * sizeof(void*));
    if (!np) return;  // OOM: skip tracking, depth guard still applies
    v->items = np;
    v->cap = nc;
  }
  v->items[v->count++] = p;
}

static void js_vm_visit_pop(JSVMTransferVisit* v, void* p) {
  for (int i = v->count - 1; i >= 0; i--) {
    if (v->items[i] == p) {
      v->items[i] = v->items[--v->count];
      return;
    }
  }
}

static int js_vm_visit_contains(JSVMTransferVisit* v, void* p) {
  for (int i = 0; i < v->count; i++) {
    if (v->items[i] == p) return 1;
  }
  return 0;
}

// ------------------------------------------------------------
// Cross-context function wrapper
// ------------------------------------------------------------

typedef struct {
  JSContext* src_ctx;
  JSValue func;
  JSValue vmctx_ref;
} JSVMCrossFn;

// Set Function.prototype as the prototype of the cross-fn wrapper,
// so that .apply, .call, .bind, etc. are available.
// QuickJS's Function.prototype.apply/call internally use JS_Call,
// which invokes the class's .call handler.
static void js_vm_cross_fn_set_proto(JSContext* ctx, JSValueConst wrapper) {
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue function_ctor = JS_GetPropertyStr(ctx, global, "Function");
  JSValue function_proto = JS_GetPropertyStr(ctx, function_ctor, "prototype");
  JS_SetPrototype(ctx, wrapper, function_proto);
  JS_FreeValue(ctx, function_proto);
  JS_FreeValue(ctx, function_ctor);
  JS_FreeValue(ctx, global);
  // Allow `new` on cross-fn wrappers so transferred constructors work.
  JS_SetConstructorBit(ctx, wrapper, 1);
}

static void js_vm_cross_fn_finalizer(JSRuntime* rt, JSValue obj) {
  JSVMCrossFn* data = JS_GetOpaque(obj, js_vm_cross_fn_class_id);
  if (!data) return;
  JS_FreeValueRT(rt, data->func);
  JS_FreeValueRT(rt, data->vmctx_ref);
  free(data);
}

static void js_vm_cross_fn_gc_mark(JSRuntime* rt, JSValueConst val, JS_MarkFunc* mark_func) {
  JSVMCrossFn* data = JS_GetOpaque(val, js_vm_cross_fn_class_id);
  if (!data) return;
  JS_MarkValue(rt, data->func, mark_func);
  JS_MarkValue(rt, data->vmctx_ref, mark_func);
}

static JSValue js_vm_cross_fn_call(JSContext* ctx, JSValueConst func_obj,
                                   JSValueConst this_val, int argc, JSValueConst* argv,
                                   int flags) {
  JSVMCrossFn* data = JS_GetOpaque(func_obj, js_vm_cross_fn_class_id);
  if (!data || !data->src_ctx) {
    return JS_ThrowTypeError(ctx, "Invalid cross-context function");
  }

  JSContext* src_ctx = data->src_ctx;

  JSValue* src_args = NULL;
  if (argc > 0) {
    src_args = malloc(sizeof(JSValue) * argc);
    if (!src_args) return JS_ThrowOutOfMemory(ctx);
    for (int i = 0; i < argc; i++) {
      // Arguments go from the calling context (ctx) to the function's context (src_ctx).
      // If function is from parent (vmctx_ref null): args go child→parent → parent_to_child=false
      // If function is from child (vmctx_ref set): args go parent→child → parent_to_child=true
      bool args_to_child = !JS_IsNull(data->vmctx_ref);
      src_args[i] = js_vm_transfer_value_dir(ctx, src_ctx, argv[i], args_to_child, data->vmctx_ref);
    }
  }

  JSValue src_result;
  if (flags & JS_CALL_FLAG_CONSTRUCTOR) {
    // Called with `new`: invoke as constructor in the source context.
    // this_val is the new.target (usually the wrapper itself); we use the
    // original function as both constructor and new.target.
    src_result = JS_CallConstructor(src_ctx, data->func, argc, src_args);
  } else {
    JSValue src_this = JS_UNDEFINED;
    // Transfer this_val: use JS_DupValue for direct sharing across contexts.
    // Deep transfer doesn't work well for Proxy objects and complex objects.
    // Since contexts share the same GC heap, direct sharing is safe.
    if (!JS_IsUndefined(this_val) && !JS_IsNull(this_val)) {
      src_this = JS_DupValue(src_ctx, this_val);
    }
    src_result = JS_Call(src_ctx, data->func, src_this, argc, src_args);
    if (!JS_IsUndefined(src_this)) {
      JS_FreeValue(src_ctx, src_this);
    }
  }

  if (src_args) {
    for (int i = 0; i < argc; i++) {
      JS_FreeValue(src_ctx, src_args[i]);
    }
    free(src_args);
  }

  if (JS_IsException(src_result)) {
    JSValue err = JS_GetException(src_ctx);
    if (JS_IsObject(err) || JS_IsString(err)) {
      JSValue transferred_err = js_vm_transfer_value_dir(src_ctx, ctx, err, JS_IsNull(data->vmctx_ref), data->vmctx_ref);
      JS_FreeValue(src_ctx, err);
      if (!JS_IsUndefined(transferred_err)) {
        JS_Throw(ctx, transferred_err);
        return JS_EXCEPTION;
      }
    }
    const char* err_str = JS_ToCString(src_ctx, err);
    JS_FreeValue(src_ctx, err);
    if (err_str) {
      JS_ThrowTypeError(ctx, "%s", err_str);
      JS_FreeCString(src_ctx, err_str);
    } else {
      JS_ThrowTypeError(ctx, "Error in cross-context function call");
    }
    return JS_EXCEPTION;
  }

  // Determine transfer direction for the result:
  // If the function runs in the child context (vmctx_ref is set), the result
  // goes child→parent → parent_to_child = false.
  // If the function runs in the parent context (vmctx_ref is null), the result
  // goes parent→child → parent_to_child = true (safe to share directly).
  bool result_to_child = JS_IsNull(data->vmctx_ref);
  JSValue result = js_vm_transfer_value_dir(src_ctx, ctx, src_result, result_to_child, data->vmctx_ref);
  JS_FreeValue(src_ctx, src_result);
  return result;
}

// ------------------------------------------------------------
// Finalizers and class definitions
// ------------------------------------------------------------

static void js_vm_context_finalizer(JSRuntime* rt, JSValue obj) {
  JSVMContext* vmctx = JS_GetOpaque(obj, js_vm_context_class_id);
  if (!vmctx) return;
  if (vmctx->child_ctx) {
    js_vm_defer_context_free(vmctx->child_ctx);
  }
  JS_FreeValueRT(rt, vmctx->sandbox);
  free(vmctx);
}

static JSClassDef js_vm_context_class = {
  "VMContext",
  .finalizer = js_vm_context_finalizer,
};

static JSClassDef js_vm_cross_fn_class = {
  "VMCrossFunction",
  .finalizer = js_vm_cross_fn_finalizer,
  .gc_mark = js_vm_cross_fn_gc_mark,
  .call = js_vm_cross_fn_call,
};

// ------------------------------------------------------------
// Cross-context value transfer
// ------------------------------------------------------------

static JSValue js_vm_transfer_value(JSContext* src_ctx, JSContext* dst_ctx, JSValueConst val) {
  if (JS_IsUndefined(val) || JS_IsNull(val) || JS_IsBool(val) || JS_IsNumber(val)) {
    return JS_DupValue(dst_ctx, val);
  }

  // Functions: create a cross-context callable wrapper
  if (JS_IsFunction(src_ctx, val)) {
    JSValue wrapper = JS_NewObjectClass(dst_ctx, js_vm_cross_fn_class_id);
    if (JS_IsException(wrapper)) return wrapper;

    JSVMCrossFn* data = malloc(sizeof(JSVMCrossFn));
    if (!data) {
      JS_FreeValue(dst_ctx, wrapper);
      return JS_ThrowOutOfMemory(dst_ctx);
    }
    data->src_ctx = src_ctx;
    data->func = JS_DupValue(src_ctx, val);
    data->vmctx_ref = JS_NULL;
    JS_SetOpaque(wrapper, data);
    js_vm_cross_fn_set_proto(dst_ctx, wrapper);
    return wrapper;
  }

  // Structured clone for strings, objects, arrays
  size_t size;
  uint8_t* buf = JS_WriteObject(src_ctx, &size, val, JS_WRITE_OBJ_REFERENCE);
  if (!buf) {
    const char* str = JS_ToCString(src_ctx, val);
    if (str) {
      JSValue result = JS_NewString(dst_ctx, str);
      JS_FreeCString(src_ctx, str);
      return result;
    }
    return JS_UNDEFINED;
  }

  JSValue result = JS_ReadObject(dst_ctx, buf, size, JS_READ_OBJ_REFERENCE);
  js_free(src_ctx, buf);

  if (JS_IsException(result)) {
    // JSON fallback
    JSValue src_global = JS_GetGlobalObject(src_ctx);
    JSValue json_obj = JS_GetPropertyStr(src_ctx, src_global, "JSON");
    JSValue stringify_fn = JS_GetPropertyStr(src_ctx, json_obj, "stringify");
    JSValue json_str_val = JS_Call(src_ctx, stringify_fn, json_obj, 1, &val);
    JS_FreeValue(src_ctx, stringify_fn);
    JS_FreeValue(src_ctx, json_obj);
    JS_FreeValue(src_ctx, src_global);

    if (JS_IsException(json_str_val) || JS_IsNull(json_str_val) || JS_IsUndefined(json_str_val)) {
      JS_FreeValue(src_ctx, json_str_val);
      return JS_UNDEFINED;
    }

    const char* json_str = JS_ToCString(src_ctx, json_str_val);
    JS_FreeValue(src_ctx, json_str_val);
    if (!json_str) return JS_UNDEFINED;

    JSValue dst_global = JS_GetGlobalObject(dst_ctx);
    JSValue dst_json = JS_GetPropertyStr(dst_ctx, dst_global, "JSON");
    JSValue parse_fn = JS_GetPropertyStr(dst_ctx, dst_json, "parse");
    JSValue json_arg = JS_NewString(dst_ctx, json_str);
    JSValue result2 = JS_Call(dst_ctx, parse_fn, dst_json, 1, &json_arg);
    JS_FreeValue(dst_ctx, json_arg);
    JS_FreeValue(dst_ctx, parse_fn);
    JS_FreeValue(dst_ctx, dst_json);
    JS_FreeValue(dst_ctx, dst_global);
    JS_FreeCString(src_ctx, json_str);

    if (JS_IsException(result2)) {
      JS_FreeValue(dst_ctx, result2);
      return JS_UNDEFINED;
    }
    return result2;
  }

  return result;
}

// ------------------------------------------------------------
// Directional cross-context value transfer
// ------------------------------------------------------------

// Internal recursive implementation with cycle/depth guards.
static JSValue js_vm_transfer_value_dir_impl(JSContext* src_ctx, JSContext* dst_ctx,
                                        JSValueConst val, bool parent_to_child,
                                        JSValueConst vmctx_ref, int depth,
                                        JSVMTransferVisit* visit);

// Public entry: initialise recursion guards and delegate to impl.
static JSValue js_vm_transfer_value_dir(JSContext* src_ctx, JSContext* dst_ctx,
                                        JSValueConst val, bool parent_to_child,
                                        JSValueConst vmctx_ref) {
  JSVMTransferVisit visit = { NULL, 0, 0 };
  JSValue r = js_vm_transfer_value_dir_impl(src_ctx, dst_ctx, val, parent_to_child,
                                            vmctx_ref, 0, &visit);
  free(visit.items);
  return r;
}

static JSValue js_vm_transfer_value_dir_impl(JSContext* src_ctx, JSContext* dst_ctx,
                                        JSValueConst val, bool parent_to_child,
                                        JSValueConst vmctx_ref, int depth,
                                        JSVMTransferVisit* visit) {
  // Same context: no transfer needed, just dup the value.
  // This handles the case where a cross-fn wrapper (created for child→parent
  // transfer) is called from the SAME child context. Without this check,
  // the deep transfer would convert arrays to plain objects, breaking
  // methods like .filter(), .map(), etc.
  if (src_ctx == dst_ctx) {
    return JS_DupValue(dst_ctx, val);
  }

  // Parent → child transfer
  if (parent_to_child) {
    // Primitives: safe to share directly
    if (JS_IsUndefined(val) || JS_IsNull(val) || JS_IsBool(val) || JS_IsNumber(val)) {
      return JS_DupValue(dst_ctx, val);
    }
    // Check if it's already a cross-fn wrapper (from a previous child→parent transfer).
    // If so, share directly — it already points to the correct source context.
    if (JS_IsObject(val)) {
      JSVMCrossFn* existing = JS_GetOpaque(val, js_vm_cross_fn_class_id);
      if (existing) {
        return JS_DupValue(dst_ctx, val);
      }
    }
    // Regular functions: create a cross-fn wrapper so the function runs in
    // the PARENT context when called from the child. In QuickJS (unlike V8),
    // functions execute in the CALLING context, not the creation context.
    // Parent functions that use parent closures (e.g. fetch, req) must run
    // in the parent context to work correctly.
    if (JS_IsFunction(src_ctx, val)) {
      JSValue wrapper = JS_NewObjectClass(dst_ctx, js_vm_cross_fn_class_id);
      if (JS_IsException(wrapper)) return wrapper;
      JSVMCrossFn* data = malloc(sizeof(JSVMCrossFn));
      if (!data) {
        JS_FreeValue(dst_ctx, wrapper);
        return JS_ThrowOutOfMemory(dst_ctx);
      }
      data->src_ctx = src_ctx;
      data->func = JS_DupValue(src_ctx, val);
      data->vmctx_ref = JS_NULL;
      JS_SetOpaque(wrapper, data);
      js_vm_cross_fn_set_proto(dst_ctx, wrapper);
      return wrapper;
    }
    // Objects and other types: share directly (parent outlives child)
    return JS_DupValue(dst_ctx, val);
  }

  // Child → parent: must create wrappers and deep copies
  if (JS_IsUndefined(val) || JS_IsNull(val) || JS_IsBool(val) || JS_IsNumber(val)) {
    return JS_DupValue(dst_ctx, val);
  }

  // Functions
  if (JS_IsFunction(src_ctx, val)) {
    if (parent_to_child) {
      return JS_DupValue(dst_ctx, val);
    }
    // child -> parent: cross-fn wrapper with vmctx_ref
    JSValue wrapper = JS_NewObjectClass(dst_ctx, js_vm_cross_fn_class_id);
    if (JS_IsException(wrapper)) return wrapper;
    JSVMCrossFn* data = malloc(sizeof(JSVMCrossFn));
    if (!data) {
      JS_FreeValue(dst_ctx, wrapper);
      return JS_ThrowOutOfMemory(dst_ctx);
    }
    data->src_ctx = src_ctx;
    data->func = JS_DupValue(src_ctx, val);
    data->vmctx_ref = JS_DupValue(dst_ctx, vmctx_ref);
    JS_SetOpaque(wrapper, data);
    js_vm_cross_fn_set_proto(dst_ctx, wrapper);
    return wrapper;
  }

  // Thenables
  if (!parent_to_child) {
    JSValue then_fn = JS_GetPropertyStr(src_ctx, val, "then");
    bool is_thenable = JS_IsFunction(src_ctx, then_fn);
    JS_FreeValue(src_ctx, then_fn);
    if (is_thenable) {
      // Create proxy Promise in parent (dst_ctx)
      JSValue resolving_funcs[2];
      JSValue parent_promise = JS_NewPromiseCapability(dst_ctx, resolving_funcs);
      JSValue resolve_fn = resolving_funcs[0];
      JSValue reject_fn = resolving_funcs[1];
      if (JS_IsException(parent_promise)) {
        JS_FreeValue(dst_ctx, resolve_fn);
        JS_FreeValue(dst_ctx, reject_fn);
        return JS_NULL;
      }

      // Create cross-fn wrappers for resolve/reject in CHILD context (src_ctx)
      // vmctx_ref = JS_NULL to avoid circular finalizer chain
      JSValue wrapped_resolve = JS_NewObjectClass(src_ctx, js_vm_cross_fn_class_id);
      JSValue wrapped_reject = JS_NewObjectClass(src_ctx, js_vm_cross_fn_class_id);

      if (!JS_IsException(wrapped_resolve) && !JS_IsException(wrapped_reject)) {
        JSVMCrossFn* resolve_data = malloc(sizeof(JSVMCrossFn));
        JSVMCrossFn* reject_data = malloc(sizeof(JSVMCrossFn));
        if (resolve_data && reject_data) {
          resolve_data->src_ctx = dst_ctx;
          resolve_data->func = JS_DupValue(dst_ctx, resolve_fn);
          resolve_data->vmctx_ref = JS_NULL;
          JS_SetOpaque(wrapped_resolve, resolve_data);

          reject_data->src_ctx = dst_ctx;
          reject_data->func = JS_DupValue(dst_ctx, reject_fn);
          reject_data->vmctx_ref = JS_NULL;
          JS_SetOpaque(wrapped_reject, reject_data);
          js_vm_cross_fn_set_proto(src_ctx, wrapped_resolve);
          js_vm_cross_fn_set_proto(src_ctx, wrapped_reject);

          // Call childPromise.then(wrappedResolve, wrappedReject)
          JSValue then_fn_child = JS_GetPropertyStr(src_ctx, val, "then");
          JSValue args[] = {wrapped_resolve, wrapped_reject};
          JSValue call_result = JS_Call(src_ctx, then_fn_child, val, 2, args);
          if (JS_IsException(call_result)) {
            JSValue err = JS_GetException(src_ctx);
            JSValue transferred_err = js_vm_transfer_value(src_ctx, dst_ctx, err);
            JS_FreeValue(src_ctx, err);
            JS_Call(dst_ctx, reject_fn, JS_UNDEFINED, 1, &transferred_err);
            JS_FreeValue(dst_ctx, transferred_err);
          }
          JS_FreeValue(src_ctx, call_result);
          JS_FreeValue(src_ctx, then_fn_child);
        } else {
          free(resolve_data);
          free(reject_data);
        }
      }

      JS_FreeValue(src_ctx, wrapped_resolve);
      JS_FreeValue(src_ctx, wrapped_reject);
      JS_FreeValue(dst_ctx, resolve_fn);
      JS_FreeValue(dst_ctx, reject_fn);

      // Store vmctx_ref on proxy Promise to keep child context alive
      if (!JS_IsNull(vmctx_ref)) {
        JS_SetPropertyStr(dst_ctx, parent_promise, "__vmctx_ref__",
                          JS_DupValue(dst_ctx, vmctx_ref));
      }

      return parent_promise;
    }
  } else {
    // parent -> child: thenables can be shared directly
    JSValue then_fn = JS_GetPropertyStr(src_ctx, val, "then");
    bool is_thenable = JS_IsFunction(src_ctx, then_fn);
    JS_FreeValue(src_ctx, then_fn);
    if (is_thenable) {
      return JS_DupValue(dst_ctx, val);
    }
  }

  // For child->parent objects: use deep transfer that preserves
  // function properties as cross-fn wrappers. Structured clone would
  // strip functions, and JSON would lose them entirely.
  if (!parent_to_child && JS_IsObject(val)) {
    // Recursion guards: circular references and excessive nesting MUST NOT
    // crash the process. This mirrors structured-clone's cycle handling and
    // caps depth so a malicious/broken source cannot overflow the C stack.
    if (depth >= JSRT_VM_TRANSFER_MAX_DEPTH) {
      return JS_NULL;   // depth cap: break instead of recursing forever
    }
    void* self_ptr = JS_VALUE_GET_PTR(val);
    if (visit && js_vm_visit_contains(visit, self_ptr)) {
      return JS_NULL;   // circular reference: break the cycle
    }
    js_vm_visit_push(visit, self_ptr);

    // Check if the value is an array — must create JS_NewArray (not
    // JS_NewObject) so that Array.isArray() returns true in the
    // destination context and array methods (.filter, .map, etc.) work.
    int is_array = JS_IsArray(src_ctx, val);
    JSValue result_obj = is_array ? JS_NewArray(dst_ctx) : JS_NewObject(dst_ctx);
    if (JS_IsException(result_obj)) {
      js_vm_visit_pop(visit, self_ptr);
      return JS_NULL;
    }

    JSPropertyEnum* props;
    uint32_t n_props;
    if (JS_GetOwnPropertyNames(src_ctx, &props, &n_props, val,
        JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
      for (uint32_t i = 0; i < n_props; i++) {
        JSValue prop_val = JS_GetProperty(src_ctx, val, props[i].atom);
        JSValue transferred = js_vm_transfer_value_dir_impl(src_ctx, dst_ctx, prop_val, false,
                                                            vmctx_ref, depth + 1, visit);
        if (!JS_IsUndefined(transferred)) {
          if (is_array) {
            // For arrays, set by numeric index so length is tracked correctly.
            JS_SetProperty(dst_ctx, result_obj, props[i].atom, transferred);
          } else {
            JSValue key_val = JS_AtomToString(src_ctx, props[i].atom);
            const char* key_str = JS_ToCString(src_ctx, key_val);
            if (key_str) {
              JS_SetPropertyStr(dst_ctx, result_obj, key_str, transferred);
              JS_FreeCString(src_ctx, key_str);
            } else {
              JS_FreeValue(dst_ctx, transferred);
            }
            JS_FreeValue(src_ctx, key_val);
          }
        }
        JS_FreeValue(src_ctx, prop_val);
      }
      js_free(src_ctx, props);
    }
    js_vm_visit_pop(visit, self_ptr);
    return result_obj;
  }

  // For parent->child or non-objects: use structured clone
  size_t size;
  uint8_t* buf = JS_WriteObject(src_ctx, &size, val, JS_WRITE_OBJ_REFERENCE);
  if (!buf) {
    if (parent_to_child) {
      return JS_DupValue(dst_ctx, val);
    }
    // JSON fallback for child->parent
    const char* str = JS_ToCString(src_ctx, val);
    if (str) {
      JSValue result = JS_NewString(dst_ctx, str);
      JS_FreeCString(src_ctx, str);
      return result;
    }
    return JS_UNDEFINED;
  }

  JSValue result = JS_ReadObject(dst_ctx, buf, size, JS_READ_OBJ_REFERENCE);
  js_free(src_ctx, buf);

  if (JS_IsException(result)) {
    if (parent_to_child) {
      return JS_DupValue(dst_ctx, val);
    }
    // JSON fallback
    JSValue src_global = JS_GetGlobalObject(src_ctx);
    JSValue json_obj = JS_GetPropertyStr(src_ctx, src_global, "JSON");
    JSValue stringify_fn = JS_GetPropertyStr(src_ctx, json_obj, "stringify");
    JSValue json_str_val = JS_Call(src_ctx, stringify_fn, json_obj, 1, &val);
    JS_FreeValue(src_ctx, stringify_fn);
    JS_FreeValue(src_ctx, json_obj);
    JS_FreeValue(src_ctx, src_global);
    if (JS_IsException(json_str_val) || JS_IsNull(json_str_val) || JS_IsUndefined(json_str_val)) {
      JS_FreeValue(src_ctx, json_str_val);
      return JS_UNDEFINED;
    }
    const char* json_str = JS_ToCString(src_ctx, json_str_val);
    JS_FreeValue(src_ctx, json_str_val);
    if (!json_str) return JS_UNDEFINED;
    JSValue dst_global = JS_GetGlobalObject(dst_ctx);
    JSValue dst_json = JS_GetPropertyStr(dst_ctx, dst_global, "JSON");
    JSValue parse_fn = JS_GetPropertyStr(dst_ctx, dst_json, "parse");
    JSValue json_arg = JS_NewString(dst_ctx, json_str);
    JSValue result2 = JS_Call(dst_ctx, parse_fn, dst_json, 1, &json_arg);
    JS_FreeValue(dst_ctx, json_arg);
    JS_FreeValue(dst_ctx, parse_fn);
    JS_FreeValue(dst_ctx, dst_json);
    JS_FreeValue(dst_ctx, dst_global);
    JS_FreeCString(src_ctx, json_str);
    if (JS_IsException(result2)) {
      JS_FreeValue(dst_ctx, result2);
      return JS_UNDEFINED;
    }
    return result2;
  }

  return result;
}

// ------------------------------------------------------------
// Sandbox <-> child global property syncing
// ------------------------------------------------------------

static void js_vm_sync_sandbox_to_global(JSContext* parent_ctx, JSContext* child_ctx, JSValueConst sandbox) {
  JSValue child_global = JS_GetGlobalObject(child_ctx);

  JSPropertyEnum* props;
  uint32_t n_props;
  if (JS_GetOwnPropertyNames(parent_ctx, &props, &n_props, sandbox,
      JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
    for (uint32_t i = 0; i < n_props; i++) {
      JSValue key = JS_AtomToString(parent_ctx, props[i].atom);
      const char* key_str = JS_ToCString(parent_ctx, key);
      if (key_str) {
        JSValue val = JS_GetProperty(parent_ctx, sandbox, props[i].atom);
        JSValue transferred = js_vm_transfer_value_dir(parent_ctx, child_ctx, val, true, JS_NULL);
        JS_SetPropertyStr(child_ctx, child_global, key_str, transferred);
        JS_FreeValue(parent_ctx, val);
        JS_FreeCString(parent_ctx, key_str);
      }
      JS_FreeValue(parent_ctx, key);
    }
    js_free(parent_ctx, props);
  }

  JS_FreeValue(child_ctx, child_global);
}

static void js_vm_sync_global_to_sandbox(JSContext* parent_ctx, JSContext* child_ctx,
                                         JSValueConst sandbox, JSValueConst vmctx_ref) {
  JSValue child_global = JS_GetGlobalObject(child_ctx);

  JSPropertyEnum* props;
  uint32_t n_props;
  if (JS_GetOwnPropertyNames(child_ctx, &props, &n_props, child_global,
      JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
    for (uint32_t i = 0; i < n_props; i++) {
      JSValue key = JS_AtomToString(child_ctx, props[i].atom);
      const char* key_str = JS_ToCString(child_ctx, key);
      if (key_str) {
        JSValue child_val = JS_GetProperty(child_ctx, child_global, props[i].atom);
        // Skip shared references (same pointer = already in sandbox)
        JSValue sandbox_val = JS_GetPropertyStr(parent_ctx, sandbox, key_str);
        if (JS_VALUE_GET_PTR(child_val) == JS_VALUE_GET_PTR(sandbox_val)) {
          JS_FreeValue(parent_ctx, sandbox_val);
          JS_FreeValue(child_ctx, child_val);
          JS_FreeCString(child_ctx, key_str);
          JS_FreeValue(child_ctx, key);
          continue;
        }
        JS_FreeValue(parent_ctx, sandbox_val);
        JSValue transferred = js_vm_transfer_value_dir(child_ctx, parent_ctx, child_val, false, vmctx_ref);
        if (!JS_IsUndefined(transferred)) {
          JS_SetPropertyStr(parent_ctx, sandbox, key_str, transferred);
        }
        JS_FreeValue(child_ctx, child_val);
        JS_FreeCString(child_ctx, key_str);
      }
      JS_FreeValue(child_ctx, key);
    }
    js_free(child_ctx, props);
  }

  JS_FreeValue(child_ctx, child_global);
}

// ------------------------------------------------------------
// Error transfer
// ------------------------------------------------------------

static JSValue js_vm_transfer_error(JSContext* parent_ctx, JSContext* child_ctx) {
  JSValue err = JS_GetException(child_ctx);
  if (JS_IsNull(err) || JS_IsUndefined(err)) {
    JS_FreeValue(child_ctx, err);
    return JS_ThrowTypeError(parent_ctx, "Unknown VM error");
  }

  if (JS_IsString(err)) {
    const char* str = JS_ToCString(child_ctx, err);
    JS_FreeValue(child_ctx, err);
    if (str) {
      JSValue err_obj = JS_ThrowTypeError(parent_ctx, "%s", str);
      JS_FreeCString(child_ctx, str);
      return err_obj;
    }
    return JS_ThrowTypeError(parent_ctx, "Unknown VM error");
  }

  JSValue msg_val = JS_GetPropertyStr(child_ctx, err, "message");
  JSValue name_val = JS_GetPropertyStr(child_ctx, err, "name");
  JSValue stack_val = JS_GetPropertyStr(child_ctx, err, "stack");

  const char* msg_str = JS_ToCString(child_ctx, msg_val);
  const char* name_str = JS_ToCString(child_ctx, name_val);
  const char* stack_str = JS_ToCString(child_ctx, stack_val);

  const char* ctor_name = "Error";
  if (name_str) {
    if (strcmp(name_str, "TypeError") == 0) ctor_name = "TypeError";
    else if (strcmp(name_str, "RangeError") == 0) ctor_name = "RangeError";
    else if (strcmp(name_str, "SyntaxError") == 0) ctor_name = "SyntaxError";
    else if (strcmp(name_str, "ReferenceError") == 0) ctor_name = "ReferenceError";
    else if (strcmp(name_str, "URIError") == 0) ctor_name = "URIError";
    else if (strcmp(name_str, "EvalError") == 0) ctor_name = "EvalError";
  }

  JSValue parent_global = JS_GetGlobalObject(parent_ctx);
  JSValue error_ctor = JS_GetPropertyStr(parent_ctx, parent_global, ctor_name);
  JSValue msg_arg = JS_NewString(parent_ctx, msg_str ? msg_str : "");
  JSValue parent_err = JS_CallConstructor(parent_ctx, error_ctor, 1, &msg_arg);
  JS_FreeValue(parent_ctx, msg_arg);
  JS_FreeValue(parent_ctx, error_ctor);

  if (name_str && strcmp(name_str, ctor_name) != 0) {
    JS_SetPropertyStr(parent_ctx, parent_err, "name", JS_NewString(parent_ctx, name_str));
  }

  if (stack_str) {
    JS_SetPropertyStr(parent_ctx, parent_err, "stack", JS_NewString(parent_ctx, stack_str));
  }

  JS_FreeValue(parent_ctx, parent_global);
  JS_Throw(parent_ctx, parent_err);

  if (msg_str) JS_FreeCString(child_ctx, msg_str);
  if (name_str) JS_FreeCString(child_ctx, name_str);
  if (stack_str) JS_FreeCString(child_ctx, stack_str);
  JS_FreeValue(child_ctx, msg_val);
  JS_FreeValue(child_ctx, name_val);
  JS_FreeValue(child_ctx, stack_val);
  JS_FreeValue(child_ctx, err);

  return JS_EXCEPTION;
}

// ------------------------------------------------------------
// Timeout interrupt handler
// ------------------------------------------------------------

typedef struct {
  uint64_t start_ms;
  uint32_t timeout_ms;
  bool timed_out;
} JSVMTimeoutData;

static int64_t js_vm_get_time_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* QuickJS-Turbo(NG): JSInterruptHandler 首参为 JSContext*（Bellard 为 JSRuntime*）；
 * 本函数不使用首参，仅改类型即可兼容。 */
static int js_vm_timeout_handler(JSContext* ctx, void* opaque) {
  (void)ctx;
  JSVMTimeoutData* td = (JSVMTimeoutData*)opaque;
  if (td->timeout_ms == 0) return 0;
  int64_t elapsed = js_vm_get_time_ms() - (int64_t)td->start_ms;
  if (elapsed >= (int64_t)td->timeout_ms) {
    td->timed_out = true;
    return 1;  // Interrupt
  }
  return 0;
}

// ------------------------------------------------------------
// Core evaluation in isolated context
// ------------------------------------------------------------

static JSValue js_vm_eval_in_context(JSContext* parent_ctx, JSContext* child_ctx,
                                     const char* code, const char* filename,
                                     JSValueConst sandbox, bool sync_back,
                                     bool microtask_after_eval, uint32_t timeout_ms,
                                     JSValueConst vmctx_ref) {
  // Sync sandbox properties to child global before eval
  if (sync_back || !JS_IsNull(sandbox)) {
    js_vm_sync_sandbox_to_global(parent_ctx, child_ctx, sandbox);
  }

  // Set up timeout interrupt handler
  JSRuntime* rt = JS_GetRuntime(child_ctx);
  JSVMTimeoutData timeout_data = {0, 0, false};
  if (timeout_ms > 0) {
    timeout_data.start_ms = (uint64_t)js_vm_get_time_ms();
    timeout_data.timeout_ms = timeout_ms;
    JS_SetInterruptHandler(rt, js_vm_timeout_handler, &timeout_data);
  }

  // Evaluate code in child context
  JSValue result = JS_Eval(child_ctx, code, strlen(code),
                           filename ? filename : "evalmachine.<anonymous>",
                           JS_EVAL_TYPE_GLOBAL);

  // Restore default interrupt handler
  if (timeout_ms > 0) {
    JS_SetInterruptHandler(rt, NULL, NULL);
  }

  // Handle timeout
  if (timeout_data.timed_out) {
    if (!JS_IsException(result)) {
      JS_FreeValue(child_ctx, result);
    } else {
      JSValue err = JS_GetException(child_ctx);
      JS_FreeValue(child_ctx, err);
    }
    return JS_ThrowTypeError(parent_ctx, "Script execution timed out after %ums", timeout_ms);
  }

  // Process pending jobs (microtasks) if microtaskMode is 'afterEvaluate'
  if (microtask_after_eval) {
    for (int i = 0; i < 100; i++) {
      if (!JS_IsJobPending(rt)) break;
      JSContext* job_ctx = NULL;
      int ret = JS_ExecutePendingJob(rt, &job_ctx);
      if (ret < 0) break;
    }
  }

  // Handle exceptions
  if (JS_IsException(result)) {
    JS_FreeValue(child_ctx, result);
    return js_vm_transfer_error(parent_ctx, child_ctx);
  }

  // Sync child global properties back to sandbox
  if (sync_back) {
    js_vm_sync_global_to_sandbox(parent_ctx, child_ctx, sandbox, vmctx_ref);
  }

  // Transfer result back to parent context
  JSValue transferred = js_vm_transfer_value_dir(child_ctx, parent_ctx, result, false, vmctx_ref);
  JS_FreeValue(child_ctx, result);

  return transferred;
}

// ------------------------------------------------------------
// Option parsing helpers
// ------------------------------------------------------------

static bool js_vm_parse_bool_option(JSContext* ctx, JSValueConst options, const char* key) {
  if (!JS_IsObject(options)) return false;
  JSValue val = JS_GetPropertyStr(ctx, options, key);
  bool result = false;
  if (JS_IsBool(val)) {
    result = JS_ToBool(ctx, val);
  }
  JS_FreeValue(ctx, val);
  return result;
}

static const char* js_vm_parse_stringoption(JSContext* ctx, JSValueConst options, const char* key) {
  if (!JS_IsObject(options)) return NULL;
  JSValue val = JS_GetPropertyStr(ctx, options, key);
  const char* result = NULL;
  if (JS_IsString(val)) {
    result = JS_ToCString(ctx, val);
  }
  JS_FreeValue(ctx, val);
  return result;
}

static uint32_t js_vm_parse_int_option(JSContext* ctx, JSValueConst options, const char* key) {
  if (!JS_IsObject(options)) return 0;
  JSValue val = JS_GetPropertyStr(ctx, options, key);
  uint32_t result = 0;
  if (JS_IsNumber(val)) {
    int32_t n;
    if (JS_ToInt32(ctx, &n, val) == 0) {
      result = (uint32_t)n;
    }
  }
  JS_FreeValue(ctx, val);
  return result;
}

// ------------------------------------------------------------
// Configure child context (contextCodeGeneration)
// ------------------------------------------------------------

// Override eval and Function constructors to throw EvalError when strings=false
static JSValue js_vm_disabled_eval(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Manually create and throw EvalError since QuickJS lacks JS_ThrowEvalError
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue ctor = JS_GetPropertyStr(ctx, global, "EvalError");
  JSValue msg = JS_NewString(ctx, "Code generation from strings disallowed for this context");
  JSValue err = JS_CallConstructor(ctx, ctor, 1, &msg);
  JS_FreeValue(ctx, msg);
  JS_FreeValue(ctx, ctor);
  JS_FreeValue(ctx, global);
  JS_Throw(ctx, err);
  return JS_EXCEPTION;
}

static void js_vm_apply_code_generation_options(JSContext* parent_ctx, JSContext* child_ctx, JSValueConst options) {
  if (!JS_IsObject(options)) return;

  JSValue cg = JS_GetPropertyStr(parent_ctx, options, "contextCodeGeneration");
  if (!JS_IsObject(cg)) {
    JS_FreeValue(parent_ctx, cg);
    return;
  }

  // contextCodeGeneration.strings: if false, disable eval and Function
  bool strings_enabled = true;
  JSValue strings_val = JS_GetPropertyStr(parent_ctx, cg, "strings");
  if (JS_IsBool(strings_val)) {
    strings_enabled = JS_ToBool(parent_ctx, strings_val);
  }
  JS_FreeValue(parent_ctx, strings_val);

  if (!strings_enabled) {
    JSValue child_global = JS_GetGlobalObject(child_ctx);
    // Override eval
    JS_SetPropertyStr(child_ctx, child_global, "eval",
      JS_NewCFunction(child_ctx, js_vm_disabled_eval, "eval", 1));
    // Override Function
    JSValue eval_fn = JS_NewCFunction(child_ctx, js_vm_disabled_eval, "Function", 1);
    JS_SetPropertyStr(child_ctx, child_global, "Function", eval_fn);
    JS_FreeValue(child_ctx, child_global);
  }

  // contextCodeGeneration.wasm: if false, disable WebAssembly compile
  bool wasm_enabled = true;
  JSValue wasm_val = JS_GetPropertyStr(parent_ctx, cg, "wasm");
  if (JS_IsBool(wasm_val)) {
    wasm_enabled = JS_ToBool(parent_ctx, wasm_val);
  }
  JS_FreeValue(parent_ctx, wasm_val);

  if (!wasm_enabled) {
    JSValue child_global = JS_GetGlobalObject(child_ctx);
    JSValue wasm_obj = JS_GetPropertyStr(child_ctx, child_global, "WebAssembly");
    if (JS_IsObject(wasm_obj)) {
      JS_SetPropertyStr(child_ctx, wasm_obj, "compile",
        JS_NewCFunction(child_ctx, js_vm_disabled_eval, "compile", 1));
      JS_SetPropertyStr(child_ctx, wasm_obj, "instantiate",
        JS_NewCFunction(child_ctx, js_vm_disabled_eval, "instantiate", 1));
    }
    JS_FreeValue(child_ctx, wasm_obj);
    JS_FreeValue(child_ctx, child_global);
  }

  JS_FreeValue(parent_ctx, cg);
}

// Parse createContext options and apply to child context
static void js_vm_apply_context_options(JSContext* parent_ctx, JSContext* child_ctx, JSValueConst options) {
  if (!JS_IsObject(options)) return;

  // contextCodeGeneration
  js_vm_apply_code_generation_options(parent_ctx, child_ctx, options);

  // microtaskMode: 'afterEvaluate' -> already handled in eval function
  // contextName, contextOrigin: stored for inspector use (not applicable in QuickJS)
}

static bool js_vm_parse_microtask_mode(JSContext* ctx, JSValueConst options) {
  if (!JS_IsObject(options)) return false;
  JSValue val = JS_GetPropertyStr(ctx, options, "microtaskMode");
  bool result = false;
  if (JS_IsString(val)) {
    const char* str = JS_ToCString(ctx, val);
    if (str && strcmp(str, "afterEvaluate") == 0) {
      result = true;
    }
    if (str) JS_FreeCString(ctx, str);
  }
  JS_FreeValue(ctx, val);
  return result;
}

// ------------------------------------------------------------
// Check if argument is DONT_CONTEXTIFY
// ------------------------------------------------------------

static bool js_vm_is_dont_contextify(JSContext* ctx, JSValueConst val) {
  if (!JS_IsSymbol(val)) return false;
  return JS_StrictEq(ctx, val, js_vm_dont_contextify_val);
}

// ------------------------------------------------------------
// createContext(sandbox[, options])
// ------------------------------------------------------------

static JSValue js_vm_create_context(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue sandbox;
  bool dont_contextify = false;

  // First argument: sandbox object or DONT_CONTEXTIFY
  if (argc > 0 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
    if (js_vm_is_dont_contextify(ctx, argv[0])) {
      dont_contextify = true;
      sandbox = JS_NULL;  // No sandbox needed
    } else {
      sandbox = JS_DupValue(ctx, argv[0]);
    }
  } else {
    sandbox = JS_NewObject(ctx);
  }

  // Parse options
  bool microtask_after_eval = false;
  if (argc > 1 && JS_IsObject(argv[1])) {
    microtask_after_eval = js_vm_parse_microtask_mode(ctx, argv[1]);
  }

  // Create the child JSContext - real isolation
  JSRuntime* rt = JS_GetRuntime(ctx);
  JSContext* child_ctx = JS_NewContext(rt);
  if (!child_ctx) {
    if (!dont_contextify) JS_FreeValue(ctx, sandbox);
    return JS_ThrowTypeError(ctx, "Failed to create VM context");
  }

  // Share opaque with parent context
  JS_SetContextOpaque(child_ctx, JS_GetContextOpaque(ctx));

  // Apply context options (contextCodeGeneration, etc.)
  if (argc > 1 && JS_IsObject(argv[1])) {
    js_vm_apply_context_options(ctx, child_ctx, argv[1]);
  }

  // Copy sandbox properties to child global (unless DONT_CONTEXTIFY)
  if (!dont_contextify) {
    js_vm_sync_sandbox_to_global(ctx, child_ctx, sandbox);
  }

  // Create the VM context wrapper object
  JSValue context_obj = JS_NewObjectClass(ctx, js_vm_context_class_id);
  if (JS_IsException(context_obj)) {
    JS_FreeContext(child_ctx);
    if (!dont_contextify) JS_FreeValue(ctx, sandbox);
    return context_obj;
  }

  JSVMContext* vmctx = malloc(sizeof(JSVMContext));
  if (!vmctx) {
    JS_FreeContext(child_ctx);
    if (!dont_contextify) JS_FreeValue(ctx, sandbox);
    JS_FreeValue(ctx, context_obj);
    return JS_ThrowOutOfMemory(ctx);
  }

  vmctx->child_ctx = child_ctx;
  /* [node-standard] 不再用 vmctx->sandbox 强持有 sandbox：sandbox 现在通过
   * 隐藏属性持有本 wrapper，若 wrapper 再持有 sandbox 会形成引用环，GC 回收
   * 环时 finalizer 二次释放 sandbox -> heap-use-after-free。同步属性时由
   * runInContext 直接传入 argv[0]（即 sandbox 本身）。sandbox 生命周期由 JS 层保证。 */
  vmctx->sandbox = JS_NULL;
  vmctx->dont_contextify = dont_contextify;
  vmctx->microtask_after_eval = microtask_after_eval;

  JS_SetOpaque(context_obj, vmctx);

  /* [node-standard] 把 wrapper（持有 vmctx/finalizer）挂到 sandbox 的隐藏属性，
   * 返回 sandbox 本身（Node 标准：createContext 返回的就是传入的 sandbox 对象）。
   * 这样 `vm.createContext(sb); script.runInContext(sb)` 与标准的写法一致。
   * DONT_CONTEXTIFY 没有 sandbox，仍返回 wrapper 对象。 */
  if (!dont_contextify) {
    /* 不可枚举：避免被 sync_sandbox_to_global 当作用户属性同步进子上下文 */
    JS_DefinePropertyValueStr(ctx, sandbox, JSRT_VMCTX_HIDDEN_PROP,
                              JS_DupValue(ctx, context_obj),
                              JS_PROP_CONFIGURABLE);
    JS_FreeValue(ctx, context_obj);  /* sandbox 已持有 wrapper 引用 */
    return sandbox;
  }

  return context_obj;
}

/* [node-standard] 从 contextified 对象取出内部 wrapper：
 * 标准用法中它就是 sandbox 本身，vmctx 存在其隐藏属性指向的 wrapper 上。
 * 兼容旧用法：若对象本身带 vm_context_class opaque 则直接返回。 */
static JSValue js_vm_lookup_wrapper(JSContext* ctx, JSValueConst obj) {
  if (!JS_IsObject(obj)) return JS_EXCEPTION;
  JSVMContext* direct = JS_GetOpaque(obj, js_vm_context_class_id);
  if (direct) return JS_DupValue(ctx, obj);
  JSValue wrapper = JS_GetPropertyStr(ctx, obj, JSRT_VMCTX_HIDDEN_PROP);
  if (JS_IsException(wrapper)) return wrapper;
  if (!JS_GetOpaque(wrapper, js_vm_context_class_id)) {
    JS_FreeValue(ctx, wrapper);
    return JS_EXCEPTION;
  }
  return wrapper;
}

// ------------------------------------------------------------
// isContext(obj)
// ------------------------------------------------------------

static JSValue js_vm_is_context(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1 || !JS_IsObject(argv[0])) {
    return JS_FALSE;
  }
  /* [node-standard] 支持 sandbox 本身（隐藏属性里的 wrapper）与旧 wrapper 两种 */
  JSValue wrapper = js_vm_lookup_wrapper(ctx, argv[0]);
  if (JS_IsException(wrapper)) return JS_FALSE;
  JS_FreeValue(ctx, wrapper);
  return JS_TRUE;
}

static JSVMContext* js_vm_get_context(JSContext* ctx, JSValueConst obj) {
  if (!JS_IsObject(obj)) {
    JS_ThrowTypeError(ctx, "Expected a VM context object");
    return NULL;
  }
  /* [node-standard] 从 sandbox 隐藏属性或旧 wrapper 取 vmctx */
  JSValue wrapper = js_vm_lookup_wrapper(ctx, obj);
  if (JS_IsException(wrapper)) {
    JS_ThrowTypeError(ctx, "Invalid VM context: not a contextified object");
    return NULL;
  }
  JSVMContext* vmctx = JS_GetOpaque(wrapper, js_vm_context_class_id);
  JS_FreeValue(ctx, wrapper);
  if (!vmctx || !vmctx->child_ctx) {
    JS_ThrowTypeError(ctx, "Invalid VM context: not a contextified object");
    return NULL;
  }
  return vmctx;
}

// ------------------------------------------------------------
// Script constructor and methods
// ------------------------------------------------------------

static JSValue js_vm_script_ctor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "Script constructor requires at least code argument");
  }
  if (!JS_IsString(argv[0])) {
    return JS_ThrowTypeError(ctx, "Script code must be a string");
  }

  JSValue script_obj = JS_NewObject(ctx);
  if (JS_IsException(script_obj)) return script_obj;

  JS_SetPropertyStr(ctx, script_obj, "code", JS_DupValue(ctx, argv[0]));
  if (argc > 1) {
    JS_SetPropertyStr(ctx, script_obj, "options", JS_DupValue(ctx, argv[1]));
  } else {
    JS_SetPropertyStr(ctx, script_obj, "options", JS_UNDEFINED);
  }

  JS_SetPropertyStr(ctx, script_obj, "runInContext",
    JS_NewCFunction(ctx, js_vm_script_runInContext, "runInContext", 1));
  JS_SetPropertyStr(ctx, script_obj, "runInNewContext",
    JS_NewCFunction(ctx, js_vm_script_runInNewContext, "runInNewContext", 0));
  JS_SetPropertyStr(ctx, script_obj, "runInThisContext",
    JS_NewCFunction(ctx, js_vm_script_runInThisContext, "runInThisContext", 0));

  return script_obj;
}

// Helper: parse run options (filename, timeout, displayErrors, microtaskMode)
typedef struct {
  const char* filename;
  uint32_t timeout_ms;
  bool display_errors;
  bool microtask_after_eval;
  bool has_options;
} JSVMRunOptions;

static JSVMRunOptions js_vm_parse_run_options(JSContext* ctx, JSValueConst options,
                                               JSValueConst script_options,
                                               bool default_microtask) {
  JSVMRunOptions ro = {NULL, 0, true, default_microtask, false};

  // Check runtime options first
  if (JS_IsObject(options)) {
    ro.has_options = true;
    ro.filename = js_vm_parse_stringoption(ctx, options, "filename");
    ro.timeout_ms = js_vm_parse_int_option(ctx, options, "timeout");
    ro.microtask_after_eval = js_vm_parse_microtask_mode(ctx, options);
    // displayErrors defaults to true
    JSValue de_val = JS_GetPropertyStr(ctx, options, "displayErrors");
    if (JS_IsBool(de_val)) {
      ro.display_errors = JS_ToBool(ctx, de_val);
    }
    JS_FreeValue(ctx, de_val);
  }

  // Fall back to script constructor options
  if (!ro.filename && JS_IsObject(script_options)) {
    ro.filename = js_vm_parse_stringoption(ctx, script_options, "filename");
  }

  return ro;
}

// script.runInContext(contextifiedObject[, options])
static JSValue js_vm_script_runInContext(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "runInContext requires a contextifiedObject argument");
  }

  JSVMContext* vmctx = js_vm_get_context(ctx, argv[0]);
  if (!vmctx) return JS_EXCEPTION;

  JSValue code = JS_GetPropertyStr(ctx, this_val, "code");
  if (JS_IsException(code)) return JS_EXCEPTION;

  JSValue self_options = JS_GetPropertyStr(ctx, this_val, "options");
  JSVMRunOptions ro = js_vm_parse_run_options(ctx,
    argc > 1 ? argv[1] : JS_UNDEFINED,
    self_options,
    vmctx->microtask_after_eval);
  JS_FreeValue(ctx, self_options);

  const char* code_str = JS_ToCString(ctx, code);
  JS_FreeValue(ctx, code);
  if (!code_str) {
    if (ro.filename) JS_FreeCString(ctx, ro.filename);
    return JS_EXCEPTION;
  }

  bool sync_back = !vmctx->dont_contextify;
  /* [node-standard] argv[0] 就是 contextified sandbox 本身（标准用法），
   * 直接传它做属性同步；不再依赖 vmctx->sandbox（为破除引用环已置 NULL）。 */
  JSValue result = js_vm_eval_in_context(ctx, vmctx->child_ctx, code_str, ro.filename,
                                          vmctx->dont_contextify ? JS_NULL : argv[0],
                                          sync_back, ro.microtask_after_eval, ro.timeout_ms,
                                          argv[0]);

  JS_FreeCString(ctx, code_str);
  if (ro.filename) JS_FreeCString(ctx, ro.filename);

  return result;
}

// script.runInNewContext([contextObject[, options]])
static JSValue js_vm_script_runInNewContext(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue code = JS_GetPropertyStr(ctx, this_val, "code");
  if (JS_IsException(code)) return JS_EXCEPTION;

  bool dont_contextify = false;
  JSValue sandbox;
  if (argc > 0 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
    if (js_vm_is_dont_contextify(ctx, argv[0])) {
      dont_contextify = true;
      sandbox = JS_NULL;
    } else {
      sandbox = JS_DupValue(ctx, argv[0]);
    }
  } else {
    sandbox = JS_NewObject(ctx);
  }

  JSValue self_options = JS_GetPropertyStr(ctx, this_val, "options");
  JSVMRunOptions ro = js_vm_parse_run_options(ctx,
    argc > 1 ? argv[1] : JS_UNDEFINED,
    self_options,
    false);
  JS_FreeValue(ctx, self_options);

  JSRuntime* rt = JS_GetRuntime(ctx);
  JSContext* child_ctx = JS_NewContext(rt);
  if (!child_ctx) {
    JS_FreeValue(ctx, code);
    if (!dont_contextify) JS_FreeValue(ctx, sandbox);
    if (ro.filename) JS_FreeCString(ctx, ro.filename);
    return JS_ThrowTypeError(ctx, "Failed to create VM context");
  }

  // Share opaque
  JS_SetContextOpaque(child_ctx, JS_GetContextOpaque(ctx));

  // Apply context options
  if (argc > 1 && JS_IsObject(argv[1])) {
    js_vm_apply_context_options(ctx, child_ctx, argv[1]);
  }

  const char* code_str = JS_ToCString(ctx, code);
  JS_FreeValue(ctx, code);
  if (!code_str) {
    JS_FreeContext(child_ctx);
    if (!dont_contextify) JS_FreeValue(ctx, sandbox);
    if (ro.filename) JS_FreeCString(ctx, ro.filename);
    return JS_EXCEPTION;
  }

  // Create VMContext wrapper for proxy Promise lifetime management
  JSValue vmctx_obj = JS_NewObjectClass(ctx, js_vm_context_class_id);
  if (JS_IsException(vmctx_obj)) {
    JS_FreeCString(ctx, code_str);
    JS_FreeContext(child_ctx);
    if (!dont_contextify) JS_FreeValue(ctx, sandbox);
    if (ro.filename) JS_FreeCString(ctx, ro.filename);
    return vmctx_obj;
  }

  JSVMContext* vmctx = malloc(sizeof(JSVMContext));
  if (!vmctx) {
    JS_FreeValue(ctx, vmctx_obj);
    JS_FreeCString(ctx, code_str);
    JS_FreeContext(child_ctx);
    if (!dont_contextify) JS_FreeValue(ctx, sandbox);
    if (ro.filename) JS_FreeCString(ctx, ro.filename);
    return JS_ThrowOutOfMemory(ctx);
  }

  vmctx->child_ctx = child_ctx;
  vmctx->sandbox = JS_NULL;
  vmctx->dont_contextify = true;
  vmctx->microtask_after_eval = false;
  JS_SetOpaque(vmctx_obj, vmctx);

  bool sync_back = !dont_contextify;
  JSValue result = js_vm_eval_in_context(ctx, child_ctx, code_str, ro.filename,
                                          dont_contextify ? JS_NULL : sandbox,
                                          sync_back, ro.microtask_after_eval, ro.timeout_ms,
                                          vmctx_obj);

  JS_FreeCString(ctx, code_str);
  JS_FreeValue(ctx, vmctx_obj);
  // DON'T call JS_FreeContext(child_ctx) - let GC handle it via vmctx_obj finalizer
  if (ro.filename) JS_FreeCString(ctx, ro.filename);
  if (!dont_contextify) JS_FreeValue(ctx, sandbox);

  return result;
}

// script.runInThisContext([options])
static JSValue js_vm_script_runInThisContext(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue code = JS_GetPropertyStr(ctx, this_val, "code");
  if (JS_IsException(code)) return JS_EXCEPTION;

  const char* code_str = JS_ToCString(ctx, code);
  JS_FreeValue(ctx, code);
  if (!code_str) return JS_EXCEPTION;

  const char* filename = NULL;
  uint32_t timeout_ms = 0;
  if (argc > 0 && JS_IsObject(argv[0])) {
    filename = js_vm_parse_stringoption(ctx, argv[0], "filename");
    timeout_ms = js_vm_parse_int_option(ctx, argv[0], "timeout");
  }
  if (!filename) {
    JSValue self_options = JS_GetPropertyStr(ctx, this_val, "options");
    filename = js_vm_parse_stringoption(ctx, self_options, "filename");
    JS_FreeValue(ctx, self_options);
  }

  // Set up timeout
  JSRuntime* rt = JS_GetRuntime(ctx);
  JSVMTimeoutData timeout_data = {0, 0, false};
  if (timeout_ms > 0) {
    timeout_data.start_ms = (uint64_t)js_vm_get_time_ms();
    timeout_data.timeout_ms = timeout_ms;
    JS_SetInterruptHandler(rt, js_vm_timeout_handler, &timeout_data);
  }

  JSValue result = JS_Eval(ctx, code_str, strlen(code_str),
                           filename ? filename : "evalmachine.<anonymous>",
                           JS_EVAL_TYPE_GLOBAL);

  if (timeout_ms > 0) {
    JS_SetInterruptHandler(rt, NULL, NULL);
  }

  JS_FreeCString(ctx, code_str);
  if (filename) JS_FreeCString(ctx, filename);

  if (timeout_data.timed_out) {
    if (!JS_IsException(result)) {
      JS_FreeValue(ctx, result);
    } else {
      JSValue err = JS_GetException(ctx);
      JS_FreeValue(ctx, err);
    }
    return JS_ThrowTypeError(ctx, "Script execution timed out after %ums", timeout_ms);
  }

  return result;
}

// ------------------------------------------------------------
// createScript(code[, options])
// ------------------------------------------------------------

static JSValue js_vm_create_script(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "createScript requires code argument");
  }
  if (!JS_IsString(argv[0])) {
    return JS_ThrowTypeError(ctx, "Script code must be a string");
  }
  return js_vm_script_ctor(ctx, JS_UNDEFINED, argc, argv);
}

// ------------------------------------------------------------
// Module-level functions
// ------------------------------------------------------------

// vm.runInContext(code, contextifiedObject[, options])
static JSValue js_vm_module_runInContext(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "runInContext requires code and contextifiedObject arguments");
  }
  if (!JS_IsString(argv[0])) {
    return JS_ThrowTypeError(ctx, "Code must be a string");
  }

  JSVMContext* vmctx = js_vm_get_context(ctx, argv[1]);
  if (!vmctx) return JS_EXCEPTION;

  const char* code_str = JS_ToCString(ctx, argv[0]);
  if (!code_str) return JS_EXCEPTION;

  const char* filename = NULL;
  uint32_t timeout_ms = 0;
  bool microtask_after_eval = vmctx->microtask_after_eval;
  if (argc > 2 && JS_IsObject(argv[2])) {
    filename = js_vm_parse_stringoption(ctx, argv[2], "filename");
    timeout_ms = js_vm_parse_int_option(ctx, argv[2], "timeout");
    microtask_after_eval = js_vm_parse_microtask_mode(ctx, argv[2]);
  }

  bool sync_back = !vmctx->dont_contextify;
  JSValue result = js_vm_eval_in_context(ctx, vmctx->child_ctx, code_str, filename,
                                          vmctx->dont_contextify ? JS_NULL : vmctx->sandbox,
                                          sync_back, microtask_after_eval, timeout_ms,
                                          argv[1]);

  JS_FreeCString(ctx, code_str);
  if (filename) JS_FreeCString(ctx, filename);

  return result;
}

// vm.runInNewContext(code[, contextObject[, options]])
static JSValue js_vm_module_runInNewContext(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "runInNewContext requires code argument");
  }
  if (!JS_IsString(argv[0])) {
    return JS_ThrowTypeError(ctx, "Code must be a string");
  }

  bool dont_contextify = false;
  JSValue sandbox;
  if (argc > 1 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1])) {
    if (js_vm_is_dont_contextify(ctx, argv[1])) {
      dont_contextify = true;
      sandbox = JS_NULL;
    } else {
      sandbox = JS_DupValue(ctx, argv[1]);
    }
  } else {
    sandbox = JS_NewObject(ctx);
  }

  const char* filename = NULL;
  uint32_t timeout_ms = 0;
  bool microtask_after_eval = false;
  if (argc > 2 && JS_IsObject(argv[2])) {
    filename = js_vm_parse_stringoption(ctx, argv[2], "filename");
    timeout_ms = js_vm_parse_int_option(ctx, argv[2], "timeout");
    microtask_after_eval = js_vm_parse_microtask_mode(ctx, argv[2]);
  }

  const char* code_str = JS_ToCString(ctx, argv[0]);
  if (!code_str) {
    if (!dont_contextify) JS_FreeValue(ctx, sandbox);
    if (filename) JS_FreeCString(ctx, filename);
    return JS_EXCEPTION;
  }

  JSRuntime* rt = JS_GetRuntime(ctx);
  JSContext* child_ctx = JS_NewContext(rt);
  if (!child_ctx) {
    JS_FreeCString(ctx, code_str);
    if (!dont_contextify) JS_FreeValue(ctx, sandbox);
    if (filename) JS_FreeCString(ctx, filename);
    return JS_ThrowTypeError(ctx, "Failed to create VM context");
  }

  // Share opaque
  JS_SetContextOpaque(child_ctx, JS_GetContextOpaque(ctx));

  // Apply context options
  if (argc > 2 && JS_IsObject(argv[2])) {
    js_vm_apply_context_options(ctx, child_ctx, argv[2]);
  }

  // Create VMContext wrapper for proxy Promise lifetime management
  JSValue vmctx_obj = JS_NewObjectClass(ctx, js_vm_context_class_id);
  if (JS_IsException(vmctx_obj)) {
    JS_FreeCString(ctx, code_str);
    JS_FreeContext(child_ctx);
    if (!dont_contextify) JS_FreeValue(ctx, sandbox);
    if (filename) JS_FreeCString(ctx, filename);
    return vmctx_obj;
  }

  JSVMContext* vmctx = malloc(sizeof(JSVMContext));
  if (!vmctx) {
    JS_FreeValue(ctx, vmctx_obj);
    JS_FreeCString(ctx, code_str);
    JS_FreeContext(child_ctx);
    if (!dont_contextify) JS_FreeValue(ctx, sandbox);
    if (filename) JS_FreeCString(ctx, filename);
    return JS_ThrowOutOfMemory(ctx);
  }

  vmctx->child_ctx = child_ctx;
  vmctx->sandbox = JS_NULL;
  vmctx->dont_contextify = true;
  vmctx->microtask_after_eval = false;
  JS_SetOpaque(vmctx_obj, vmctx);

  bool sync_back = !dont_contextify;
  JSValue result = js_vm_eval_in_context(ctx, child_ctx, code_str, filename,
                                          dont_contextify ? JS_NULL : sandbox,
                                          sync_back, microtask_after_eval, timeout_ms,
                                          vmctx_obj);

  JS_FreeCString(ctx, code_str);
  JS_FreeValue(ctx, vmctx_obj);
  // DON'T call JS_FreeContext(child_ctx) - let GC handle it via vmctx_obj finalizer
  if (filename) JS_FreeCString(ctx, filename);
  if (!dont_contextify) JS_FreeValue(ctx, sandbox);

  return result;
}

// vm.runInThisContext(code[, options])
static JSValue js_vm_module_runInThisContext(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "runInThisContext requires code argument");
  }
  if (!JS_IsString(argv[0])) {
    return JS_ThrowTypeError(ctx, "Code must be a string");
  }

  const char* code_str = JS_ToCString(ctx, argv[0]);
  if (!code_str) return JS_EXCEPTION;

  const char* filename = NULL;
  uint32_t timeout_ms = 0;
  if (argc > 1 && JS_IsObject(argv[1])) {
    filename = js_vm_parse_stringoption(ctx, argv[1], "filename");
    timeout_ms = js_vm_parse_int_option(ctx, argv[1], "timeout");
  }

  JSRuntime* rt = JS_GetRuntime(ctx);
  JSVMTimeoutData timeout_data = {0, 0, false};
  if (timeout_ms > 0) {
    timeout_data.start_ms = (uint64_t)js_vm_get_time_ms();
    timeout_data.timeout_ms = timeout_ms;
    JS_SetInterruptHandler(rt, js_vm_timeout_handler, &timeout_data);
  }

  JSValue result = JS_Eval(ctx, code_str, strlen(code_str),
                           filename ? filename : "evalmachine.<anonymous>",
                           JS_EVAL_TYPE_GLOBAL);

  if (timeout_ms > 0) {
    JS_SetInterruptHandler(rt, NULL, NULL);
  }

  JS_FreeCString(ctx, code_str);
  if (filename) JS_FreeCString(ctx, filename);

  if (timeout_data.timed_out) {
    if (!JS_IsException(result)) {
      JS_FreeValue(ctx, result);
    } else {
      JSValue err = JS_GetException(ctx);
      JS_FreeValue(ctx, err);
    }
    return JS_ThrowTypeError(ctx, "Script execution timed out after %ums", timeout_ms);
  }

  return result;
}

// ------------------------------------------------------------
// vm.compileFunction(code[, params[, options]])
// ------------------------------------------------------------

static JSValue js_vm_compile_function(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1 || !JS_IsString(argv[0])) {
    return JS_ThrowTypeError(ctx, "compileFunction requires code string");
  }

  const char* code_str = JS_ToCString(ctx, argv[0]);
  if (!code_str) return JS_EXCEPTION;

  // Build function wrapper code
  // Collect parameter names
  char params_str[1024] = {0};
  if (argc > 1 && JS_IsArray(ctx, argv[1])) {
    JSValue length_val = JS_GetPropertyStr(ctx, argv[1], "length");
    int32_t len;
    JS_ToInt32(ctx, &len, length_val);
    JS_FreeValue(ctx, length_val);

    for (int i = 0; i < len && i < 100; i++) {
      JSValue elem = JS_GetPropertyUint32(ctx, argv[1], i);
      const char* param = JS_ToCString(ctx, elem);
      if (param) {
        if (i > 0) strncat(params_str, ", ", sizeof(params_str) - strlen(params_str) - 1);
        strncat(params_str, param, sizeof(params_str) - strlen(params_str) - 1);
        JS_FreeCString(ctx, param);
      }
      JS_FreeValue(ctx, elem);
    }
  }

  // Get filename from options
  const char* filename = NULL;
  if (argc > 2 && JS_IsObject(argv[2])) {
    filename = js_vm_parse_stringoption(ctx, argv[2], "filename");
  }

  // Wrap code in a function
  size_t wrapper_size = strlen(code_str) + strlen(params_str) + 64;
  char* wrapper = malloc(wrapper_size);
  if (!wrapper) {
    JS_FreeCString(ctx, code_str);
    if (filename) JS_FreeCString(ctx, filename);
    return JS_ThrowOutOfMemory(ctx);
  }
  snprintf(wrapper, wrapper_size, "(function(%s){%s})", params_str, code_str);

  JSValue result = JS_Eval(ctx, wrapper, strlen(wrapper),
                           filename ? filename : "evalmachine.<anonymous>",
                           JS_EVAL_TYPE_GLOBAL);

  free(wrapper);
  JS_FreeCString(ctx, code_str);
  if (filename) JS_FreeCString(ctx, filename);

  return result;
}

// ------------------------------------------------------------
// Module initialization
// ------------------------------------------------------------

static bool vm_classes_initialized = false;

JSValue JSRT_InitNodeVM(JSContext* ctx) {
  if (!vm_classes_initialized) {
    JS_NewClassID(&js_vm_context_class_id);
    JS_NewClass(JS_GetRuntime(ctx), js_vm_context_class_id, &js_vm_context_class);
    JS_NewClassID(&js_vm_cross_fn_class_id);
    JS_NewClass(JS_GetRuntime(ctx), js_vm_cross_fn_class_id, &js_vm_cross_fn_class);
    vm_classes_initialized = true;
  }

  // Create DONT_CONTEXTIFY symbol (unique per context)
  js_vm_dont_contextify_val = JS_Eval(ctx, "Symbol('vm.constants.DONT_CONTEXTIFY')",
                                       strlen("Symbol('vm.constants.DONT_CONTEXTIFY')"),
                                       "<vm>", JS_EVAL_TYPE_GLOBAL);

  JSValue vm_obj = JS_NewObject(ctx);

  // Script constructor
  JSValue script_ctor = JS_NewCFunction2(ctx, js_vm_script_ctor, "Script", 2,
                                         JS_CFUNC_constructor, 0);
  JS_SetPropertyStr(ctx, vm_obj, "Script", script_ctor);

  // Script prototype methods
  JSValue script_proto = JS_GetPropertyStr(ctx, script_ctor, "prototype");
  JS_SetPropertyStr(ctx, script_proto, "runInContext",
    JS_NewCFunction(ctx, js_vm_script_runInContext, "runInContext", 1));
  JS_SetPropertyStr(ctx, script_proto, "runInNewContext",
    JS_NewCFunction(ctx, js_vm_script_runInNewContext, "runInNewContext", 0));
  JS_SetPropertyStr(ctx, script_proto, "runInThisContext",
    JS_NewCFunction(ctx, js_vm_script_runInThisContext, "runInThisContext", 0));
  JS_FreeValue(ctx, script_proto);

  // VM functions
  JS_SetPropertyStr(ctx, vm_obj, "createContext",
    JS_NewCFunction(ctx, js_vm_create_context, "createContext", 2));
  JS_SetPropertyStr(ctx, vm_obj, "isContext",
    JS_NewCFunction(ctx, js_vm_is_context, "isContext", 1));
  JS_SetPropertyStr(ctx, vm_obj, "createScript",
    JS_NewCFunction(ctx, js_vm_create_script, "createScript", 2));
  JS_SetPropertyStr(ctx, vm_obj, "compileFunction",
    JS_NewCFunction(ctx, js_vm_compile_function, "compileFunction", 3));

  // Module-level run functions
  JS_SetPropertyStr(ctx, vm_obj, "runInContext",
    JS_NewCFunction(ctx, js_vm_module_runInContext, "runInContext", 3));
  JS_SetPropertyStr(ctx, vm_obj, "runInNewContext",
    JS_NewCFunction(ctx, js_vm_module_runInNewContext, "runInNewContext", 3));
  JS_SetPropertyStr(ctx, vm_obj, "runInThisContext",
    JS_NewCFunction(ctx, js_vm_module_runInThisContext, "runInThisContext", 2));

  // vm.constants (Node.js standard)
  JSValue constants_obj = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, constants_obj, "USE_MAIN_CONTEXT_DEFAULT_LOADER", JS_NewInt32(ctx, 0));
  JS_SetPropertyStr(ctx, constants_obj, "DONT_CONTEXTIFY", JS_DupValue(ctx, js_vm_dont_contextify_val));
  // Script type constants
  JS_SetPropertyStr(ctx, constants_obj, "SCRIPT_TYPE_INVALID", JS_NewInt32(ctx, 0));
  JS_SetPropertyStr(ctx, constants_obj, "SCRIPT_TYPE_SCRIPT", JS_NewInt32(ctx, 1));
  JS_SetPropertyStr(ctx, constants_obj, "SCRIPT_TYPE_MODULE", JS_NewInt32(ctx, 2));
  JS_SetPropertyStr(ctx, constants_obj, "SCRIPT_TYPE_FUNCTION", JS_NewInt32(ctx, 3));
  JS_SetPropertyStr(ctx, vm_obj, "constants", constants_obj);
  // Backward compat alias
  JS_SetPropertyStr(ctx, vm_obj, "SCRIPT_TYPES_INVALID", JS_DupValue(ctx, constants_obj));

  return vm_obj;
}

// ESM module initialization
int js_node_vm_init(JSContext* ctx, JSModuleDef* m) {
  JSValue vm_obj = JSRT_InitNodeVM(ctx);

  JS_SetModuleExport(ctx, m, "Script", JS_GetPropertyStr(ctx, vm_obj, "Script"));
  JS_SetModuleExport(ctx, m, "createContext", JS_GetPropertyStr(ctx, vm_obj, "createContext"));
  JS_SetModuleExport(ctx, m, "isContext", JS_GetPropertyStr(ctx, vm_obj, "isContext"));
  JS_SetModuleExport(ctx, m, "createScript", JS_GetPropertyStr(ctx, vm_obj, "createScript"));
  JS_SetModuleExport(ctx, m, "compileFunction", JS_GetPropertyStr(ctx, vm_obj, "compileFunction"));
  JS_SetModuleExport(ctx, m, "runInContext", JS_GetPropertyStr(ctx, vm_obj, "runInContext"));
  JS_SetModuleExport(ctx, m, "runInNewContext", JS_GetPropertyStr(ctx, vm_obj, "runInNewContext"));
  JS_SetModuleExport(ctx, m, "runInThisContext", JS_GetPropertyStr(ctx, vm_obj, "runInThisContext"));
  JS_SetModuleExport(ctx, m, "constants", JS_GetPropertyStr(ctx, vm_obj, "constants"));
  JS_SetModuleExport(ctx, m, "default", JS_DupValue(ctx, vm_obj));

  JS_FreeValue(ctx, vm_obj);
  return 0;
}
