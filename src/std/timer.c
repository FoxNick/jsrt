#include "timer.h"

#include <inttypes.h>
#include <quickjs.h>
#include <stdlib.h>

#include "../util/jsutils.h"
#include "../util/macro.h"
#include "../node/process/process.h"
#include "../node/process/process_node.h"
#include "../node/node_modules.h"

typedef struct JSRT_Timer {
  JSRT_Runtime* rt;
  uv_timer_t uv_timer;
  uint64_t timeout;
  bool is_interval;
  uint64_t timer_id;  // Add our own timer ID field
  bool unreffed;      // true after timer.unref()
  JSValue timer_obj;  // Reference to the JS timer object (for clearing opaque)
  JSValue this_val;
  int argc;
  JSValue* argv;
  JSValue callback;
  // AsyncLocalStorage snapshot captured at timer creation (capsid ALS-ISO-01
  // host bridge: jsrt timers fire from libuv with a direct JS_Call instead of
  // the engine job queue, so the snapshot must ride the timer record).
  JSValue als_snapshot;
  // Linkage for the active-timer registry, which maps the integer timer id
  // returned to JavaScript back to the internal JSRT_Timer struct so that
  // clearTimeout/clearInterval can cancel a timer by its integer id.
  struct JSRT_Timer* prev;
  struct JSRT_Timer* next;
} JSRT_Timer;

static void jsrt_timer_free(JSRT_Timer* timer);
static void jsrt_timer_close_callback(uv_handle_t* handle);

static JSValue jsrt_set_timeout(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue jsrt_set_interval(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue jsrt_start_timer(bool is_interval, JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue jsrt_stop_timer(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static void jsrt_on_timer_callback(uv_timer_t* timer);

// ---------------------------------------------------------------------------
// Active timer registry — PER RUNTIME.
//
// The HTML Living Standard requires setTimeout/setInterval to return an
// integer timer id and clearTimeout/clearInterval to accept that integer id.
// Each JSRT_Runtime owns its own doubly-linked list of active timers keyed by
// timer_id. This is essential for worker_threads: multiple runtimes coexist in
// one process, and a single global list caused cross-runtime teardown to stop
// another runtime's uv_timer (heap corruption / SIGSEGV).
// ---------------------------------------------------------------------------
static JSRT_Timer** timers_head_of(JSRT_Runtime* rt) {
  return (JSRT_Timer**)&rt->timers_head;
}

static void jsrt_timer_registry_add(JSRT_Runtime* rt, JSRT_Timer* timer) {
  JSRT_Timer** head = timers_head_of(rt);
  timer->prev = NULL;
  timer->next = *head;
  if (*head != NULL) (*head)->prev = timer;
  *head = timer;
}

static void jsrt_timer_registry_remove(JSRT_Runtime* rt, JSRT_Timer* timer) {
  JSRT_Timer** head = timers_head_of(rt);
  if (timer->prev != NULL) {
    timer->prev->next = timer->next;
  } else {
    *head = timer->next;
  }
  if (timer->next != NULL) {
    timer->next->prev = timer->prev;
  }
  timer->prev = NULL;
  timer->next = NULL;
}

static JSRT_Timer* jsrt_timer_registry_find(JSRT_Runtime* rt, uint64_t timer_id) {
  JSRT_Timer* cur = *timers_head_of(rt);
  while (cur != NULL) {
    if (cur->timer_id == timer_id) return cur;
    cur = cur->next;
  }
  return NULL;
}

static __thread JSClassID timer_class_id;
static void jsrt_timer_finalizer(JSRuntime* rt, JSValue val) {
  JSRT_Timer* timer = JS_GetOpaque(val, timer_class_id);
  if (timer) {
    // Prevent double-free: clear opaque pointer immediately
    JS_SetOpaque(val, NULL);

    // Only touch a live handle. During runtime teardown JSRT_RuntimeFree's
    // uv_walk() may already have closed (and removed from libuv's timer heap)
    // this handle; calling uv_timer_stop on a closing/closed handle performs
    // heap_remove on an invalid node -> SIGSEGV (si_addr=0x0). The close
    // callback still frees the JSValues / allocation.
    if (!uv_is_closing((uv_handle_t*)&timer->uv_timer)) {
      uv_timer_stop(&timer->uv_timer);
      /* Remove from the per-runtime id registry so a stray clearTimeout can
       * no longer find a timer whose opaque was just cleared. */
      if (timer->rt) jsrt_timer_registry_remove(timer->rt, timer);
      uv_close((uv_handle_t*)&timer->uv_timer, jsrt_timer_close_callback);
    }
  }
}
static JSClassDef timer_class = {
    "Timer",
    .finalizer = jsrt_timer_finalizer,
};

// Timer.prototype.unref() / ref() / hasRef() / refresh() / close()
// Node.js: setTimeout/setInterval return a Timer object with these methods.
static JSRT_Timer* jsrt_timer_this(JSContext* ctx, JSValueConst this_val) {
  return JS_GetOpaque(this_val, timer_class_id);
}

static JSValue jsrt_timer_unref(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Timer* timer = jsrt_timer_this(ctx, this_val);
  if (timer && !uv_is_closing((uv_handle_t*)&timer->uv_timer)) {
    uv_unref((uv_handle_t*)&timer->uv_timer);
    timer->unreffed = true;
  }
  return JS_DupValue(ctx, this_val);
}

static JSValue jsrt_timer_ref(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Timer* timer = jsrt_timer_this(ctx, this_val);
  if (timer && !uv_is_closing((uv_handle_t*)&timer->uv_timer)) {
    uv_ref((uv_handle_t*)&timer->uv_timer);
    timer->unreffed = false;
  }
  return JS_DupValue(ctx, this_val);
}

static JSValue jsrt_timer_has_ref(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Timer* timer = jsrt_timer_this(ctx, this_val);
  return JS_NewBool(ctx, timer ? !timer->unreffed : false);
}

static JSValue jsrt_timer_refresh(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Timer* timer = jsrt_timer_this(ctx, this_val);
  if (timer && !uv_is_closing((uv_handle_t*)&timer->uv_timer)) {
    uint64_t delay = timer->timeout > 0 ? timer->timeout : 1;
    uv_update_time(timer->rt->uv_loop);
    uv_timer_start(&timer->uv_timer, jsrt_on_timer_callback, delay, timer->is_interval ? delay : 0);
  }
  return JS_DupValue(ctx, this_val);
}

static JSValue jsrt_timer_close(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Timer* timer = jsrt_timer_this(ctx, this_val);
  if (timer) {
    if (timer->rt) jsrt_timer_registry_remove(timer->rt, timer);
    JS_SetOpaque(this_val, NULL);
    jsrt_timer_free(timer);
  }
  return JS_UNDEFINED;
}

static const JSCFunctionListEntry timer_proto_funcs[] = {
    JS_CFUNC_DEF("unref", 0, jsrt_timer_unref),
    JS_CFUNC_DEF("ref", 0, jsrt_timer_ref),
    JS_CFUNC_DEF("hasRef", 0, jsrt_timer_has_ref),
    JS_CFUNC_DEF("refresh", 0, jsrt_timer_refresh),
    JS_CFUNC_DEF("close", 0, jsrt_timer_close),
};

void JSRT_RuntimeSetupStdTimer(JSRT_Runtime* rt) {
  JSValue timer_proto;
  JS_NewClassID(&timer_class_id);
  JS_NewClass(rt->rt, timer_class_id, &timer_class);
  timer_proto = JS_NewObject(rt->ctx);
  JS_SetPropertyFunctionList(rt->ctx, timer_proto, timer_proto_funcs, countof(timer_proto_funcs));
  JS_SetClassProto(rt->ctx, timer_class_id, timer_proto);

  JS_SetPropertyStr(rt->ctx, rt->global, "setTimeout", JS_NewCFunction(rt->ctx, jsrt_set_timeout, "setTimeout", 2));
  JS_SetPropertyStr(rt->ctx, rt->global, "setInterval", JS_NewCFunction(rt->ctx, jsrt_set_interval, "setInterval", 2));
  JS_SetPropertyStr(rt->ctx, rt->global, "clearTimeout", JS_NewCFunction(rt->ctx, jsrt_stop_timer, "clearTimeout", 1));
  JS_SetPropertyStr(rt->ctx, rt->global, "clearInterval",
                    JS_NewCFunction(rt->ctx, jsrt_stop_timer, "clearInterval", 1));
  /*
   * setImmediate / clearImmediate are registered here by node_timers.c, which
   * implements them on top of libuv's prepare phase.
   *
   * They used to be registered here as a plain 0ms uv_timer, which was wrong
   * in two ways:
   *   - the global setImmediate and require('timers').setImmediate were two
   *     different implementations with separate id spaces, so
   *     require('timers').clearImmediate(id) could not cancel a global
   *     setImmediate (and clearTimeout could cancel an immediate);
   *   - a 0ms timer fires in the timers phase, so setImmediate ran before
   *     setTimeout(fn, 0) instead of after it like Node.
   */
  JSRT_AddNodeTimerGlobals(rt->ctx);
}

static JSValue jsrt_set_timeout(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  return jsrt_start_timer(false, ctx, this_val, argc, argv);
}

static JSValue jsrt_set_interval(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  return jsrt_start_timer(true, ctx, this_val, argc, argv);
}

static JSValue jsrt_start_timer(bool is_interval, JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Runtime* rt = JS_GetContextOpaque(ctx);

  int64_t timeout = 0;
  JSValue callback;
  if (argc < 1) {
    return JS_ThrowTypeError(rt->ctx, "The \"callback\" argument must be of type function. Received undefined");
  } else if (argc == 1) {
    callback = argv[0];
    // timeout remains 0 for missing timeout argument
  } else {
    callback = argv[0];
    if (JS_IsUndefined(argv[1]) || JS_IsNull(argv[1])) {
      // Undefined or null timeout should be treated as 0
      timeout = 0;
    } else {
      int status = JS_ToInt64(rt->ctx, &timeout, argv[1]);
      if (status != 0) {
        JSRT_Debug("failed to convert timeout to int64_t: status=%d, value=%p", status, &argv[1]);
        timeout = 0;  // Default to 0 on conversion failure
      }
      // Negative timeouts should be clamped to 0 (WPT requirement)
      if (timeout < 0) {
        timeout = 0;
      }
    }
  }
  if (!JS_IsFunction(ctx, callback)) {
    return JS_ThrowTypeError(rt->ctx, "The \"callback\" argument must be of type function. Received type %s",
                             JSRT_GetTypeofJSValue(ctx, callback));
  }

  JSRT_Timer* timer = malloc(sizeof(JSRT_Timer));
  timer->rt = rt;
  timer->uv_timer.data = timer;
  timer->timeout = (uint64_t)timeout;
  timer->is_interval = is_interval;
  timer->timer_id = rt->next_timer_id++;  // Per-runtime timer ID
  timer->unreffed = false;
  // Pre-initialize timer_obj/registry links so the uv close callback and the
  // registry stay safe if we have to bail out before the internal Timer object
  // is created (e.g. uv_timer_start failure).
  timer->timer_obj = JS_UNDEFINED;
  timer->prev = NULL;
  timer->next = NULL;
  timer->callback = JS_DupValue(rt->ctx, callback);
  // Capture the ALS snapshot at creation so the uv callback runs under the
  // context that scheduled the timer (capsid ALS-ISO-01 host bridge).
  timer->als_snapshot = JS_GetAsyncLocalSnapshot(rt->ctx);
  timer->this_val = JS_DupValue(rt->ctx, this_val);
  timer->argc = argc - 2;
  if (timer->argc > 0) {
    timer->argv = malloc(timer->argc * sizeof(JSValue));
    for (int i = 0; i < timer->argc; i++) {
      timer->argv[i] = JS_DupValue(rt->ctx, argv[i + 2]);
    }
  } else {
    timer->argv = NULL;
  }

  uv_timer_init(rt->uv_loop, &timer->uv_timer);

  /*
   * Node clamps a setTimeout delay of 0 (or any sub-millisecond value) to
   * 1ms. libuv would otherwise arm the timer with a 0ms deadline, making it
   * fire in the very next timers phase - i.e. before a setImmediate() that
   * was scheduled in the same turn. Node runs the immediate first in that
   * situation, so the 1ms floor is what keeps the ordering right.
   *
   * libuv's loop->time has millisecond granularity, so a 1ms deadline can
   * still land inside the current timers phase. The deadline is therefore
   * pushed to the next millisecond boundary, which puts the timer into the
   * following timers phase - exactly where Node's 1ms timeout lands.
   */
  uint64_t timer_delay = timer->timeout > 0 ? timer->timeout : 1;

  // For intervals, ensure repeat interval is at least 1ms (0 means no repeat in libuv)
  uint64_t repeat_interval = is_interval ? timer_delay : 0;
  // uv_timer_start bases the deadline on loop->time, which libuv only refreshes
  // at the start of uv_run(). Without an explicit update here, a timer created
  // after a long stretch of JS execution (or between loop iterations) can fire
  // almost immediately. Node's getLibuvNow() refreshes the cached time on every
  // read, so mirror that behaviour before computing the deadline.
  uv_update_time(rt->uv_loop);
  int status = uv_timer_start(&timer->uv_timer, jsrt_on_timer_callback, timer_delay, repeat_interval);
  if (status != 0) {
    // uv_timer_start failed: the handle was init'd but never started and was
    // never added to the id registry. Stop/close the handle and release the
    // allocated resources through the normal close-callback path.
    jsrt_timer_free(timer);
    return JS_ThrowInternalError(rt->ctx, "uv_timer_start error: status=%d", status);
  }

  // Register the started timer so clearTimeout/clearInterval can look it up by
  // the integer id returned to JavaScript.
  jsrt_timer_registry_add(rt, timer);

  // Node.js: setTimeout/setInterval return a Timer object (with .id, .unref(),
  // .ref(), .hasRef(), .refresh(), .close()). clearTimeout/clearInterval accept
  // either that object or the numeric id, so both stay supported.
  JSValue result = JS_NewObjectClass(rt->ctx, timer_class_id);
  if (!JS_IsException(result)) {
    // Store reference to timer object for clearing opaque later
    timer->timer_obj = JS_DupValue(rt->ctx, result);
    JS_SetOpaque(result, timer);
    JS_SetPropertyStr(rt->ctx, result, "id", JS_NewInt64(rt->ctx, (int64_t)timer->timer_id));
    // Transfer the creation reference to JavaScript.
    return result;
  }

  // Object allocation failed: fall back to the numeric id.
  return JS_NewInt32(rt->ctx, (int32_t)timer->timer_id);
}

static JSValue jsrt_stop_timer(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)this_val;
  JSRT_Runtime* rt = (JSRT_Runtime*)JS_GetContextOpaque(ctx);
  if (!rt) return JS_UNDEFINED;

  // Node.js: clearTimeout/clearInterval accept either a Timer object or the
  // numeric id returned by setTimeout/setInterval.
  if (argc > 0 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
    JSRT_Timer* timer = JS_GetOpaque(argv[0], timer_class_id);
    if (timer != NULL) {
      jsrt_timer_registry_remove(rt, timer);
      JS_SetOpaque(argv[0], NULL);
      jsrt_timer_free(timer);
    } else {
      int32_t id = 0;
      if (JS_ToInt32(ctx, &id, argv[0]) == 0 && id > 0) {
        JSRT_Timer* by_id = jsrt_timer_registry_find(rt, (uint64_t)id);
        if (by_id != NULL) {
          jsrt_timer_registry_remove(rt, by_id);
          JS_SetOpaque(by_id->timer_obj, NULL);
          jsrt_timer_free(by_id);
        }
      }
    }
  }

  return JS_UNDEFINED;
}

void jsrt_on_timer_callback(uv_timer_t* uv_timer) {
  JSRT_Timer* timer = uv_timer->data;
  if (!timer) {
    JSRT_Debug("Timer callback called with NULL timer data");
    return;
  }

  JSValue this_val = timer->this_val;
  int argc = timer->argc;
  JSValue* argv = timer->argv;
  JSValue callback = timer->callback;

  // Run the callback under the snapshot captured at timer creation
  // (capsid ALS-ISO-01 host bridge), then restore the outer snapshot.
  // Swap consumes the installed reference, so dup the record's snapshot:
  // interval timers fire repeatedly and the struct field stays valid.
  JSValue als_fire = JS_DupValue(timer->rt->ctx, timer->als_snapshot);
  JSValue als_prev = JS_SwapAsyncLocalSnapshot(timer->rt->ctx, als_fire);
  JSValue ret = JS_Call(timer->rt->ctx, callback, this_val, argc, argv);
  JSValue als_restored = JS_SwapAsyncLocalSnapshot(timer->rt->ctx, als_prev);
  JS_FreeValue(timer->rt->ctx, als_restored);
  if (JS_IsException(ret)) {
    JSValue e = JS_GetException(timer->rt->ctx);
    // Node semantics: an exception thrown in a timer callback goes through
    // process.uncaughtException when a listener exists. Only fall back to the
    // deferred print-and-exit path when it was not handled.
    bool handled = jsrt_process_emit_uncaught_exception(timer->rt->ctx, e);
    if (!handled) {
      JSRT_RuntimeAddExceptionValue(timer->rt, e);
      /* Node exits with code 1 when an uncaught exception was not handled. */
      jsrt_process_set_exit_code_internal(timer->rt->ctx, 1);
    } else {
      JSRT_RuntimeFreeValue(timer->rt, e);
    }
  }
  JSRT_RuntimeFreeValue(timer->rt, ret);

  /*
   * Node runs a microtask checkpoint after EVERY timer callback, not once
   * per loop turn: a promise reaction scheduled by a timer callback is
   * drained before the next timer callback runs.
   *
   *   setTimeout(() => { log('T1'); Promise.resolve().then(() => log('M1')); }, 0);
   *   setTimeout(() => log('T2'), 0);
   *
   * Node logs "T1 M1 T2", so drain the job queue here (nextTick first, then
   * promise jobs) before returning to the timers phase.
   */
  if (timer->rt) {
    JSRuntime* qjs_runtime = JS_GetRuntime(timer->rt->ctx);
    while (jsrt_process_has_next_tick(timer->rt->ctx) || JS_IsJobPending(qjs_runtime)) {
      if (!JSRT_RuntimeRunTicket(timer->rt)) {
        break;
      }
    }
  }

  if (!timer->is_interval && !uv_is_closing((uv_handle_t*)&timer->uv_timer)) {
    // One-shot timer has fired: remove it from the id registry before freeing
    // so a late clearTimeout(id) cannot find a timer that is already gone.
    jsrt_timer_registry_remove(timer->rt, timer);
    // Clear opaque pointer BEFORE freeing to prevent finalizer from accessing freed memory
    JS_SetOpaque(timer->timer_obj, NULL);
    jsrt_timer_free(timer);
  }
}

// Close callback that safely frees the timer after handle is closed
static void jsrt_timer_close_callback(uv_handle_t* handle) {
  if (!handle || !handle->data) {
    JSRT_Debug("Timer close callback called with NULL handle or data");
    return;
  }

  JSRT_Timer* timer = (JSRT_Timer*)handle->data;
  JSRT_Debug("TimerCloseCallback: timer=%p id=%" PRIu64, timer, timer->timer_id);

  // Only free JSValues if runtime and context are still valid
  // During runtime teardown, these may already be freed
  if (timer->rt && timer->rt->ctx) {
    JSRT_RuntimeFreeValue(timer->rt, timer->timer_obj);
    timer->timer_obj = JS_UNDEFINED;
    JSRT_RuntimeFreeValue(timer->rt, timer->callback);
    timer->callback = JS_UNDEFINED;
    JSRT_RuntimeFreeValue(timer->rt, timer->als_snapshot);
    timer->als_snapshot = JS_UNDEFINED;
    JSRT_RuntimeFreeValue(timer->rt, timer->this_val);
    timer->this_val = JS_UNDEFINED;

    // Free the copied arguments
    if (timer->argv) {
      for (int i = 0; i < timer->argc; i++) {
        JSRT_RuntimeFreeValue(timer->rt, timer->argv[i]);
      }
      free(timer->argv);
      timer->argv = NULL;
    }
  } else {
    // Runtime is being torn down, just free the argv array
    if (timer->argv) {
      free(timer->argv);
      timer->argv = NULL;
    }
  }

  free(timer);
}

static void jsrt_timer_free(JSRT_Timer* timer) {
  if (!timer) {
    JSRT_Debug("Timer free called with NULL timer");
    return;
  }

  JSRT_Debug("TimerFree: timer=%p id=%" PRIu64, timer, timer->timer_id);
  int status = uv_timer_stop(&timer->uv_timer);
  JSRT_Debug("uv_timer_stop: id=%" PRIu64 " status=%d", timer->timer_id, status);

  // Close the handle with proper callback to ensure safe cleanup
  uv_close((uv_handle_t*)&timer->uv_timer, jsrt_timer_close_callback);
}
