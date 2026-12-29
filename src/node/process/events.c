#include <quickjs.h>
#include <stdlib.h>
#include <string.h>
#include "../../util/debug.h"
#include "process.h"
#include "process_state.h"

// Forward declaration from quickjs-libc
void js_std_dump_error(JSContext* ctx);
void js_std_dump_error_value(JSContext* ctx, JSValueConst exc);

/* Reentrant-cleanup guard: process.exit() emitted from inside an exit listener
 * (or a uv signal callback firing during emit) can call jsrt_process_cleanup_events()
 * while emit_event() is still walking st->listeners.  Releasing the listeners
 * there leaves emit_event holding dangling `listener`/`next` pointers, and the next
 * strcmp(listener->event_name, ...) dereferences freed memory (si_addr=0x0 SIGSEGV
 * observed on Android arm64).  st->cleanup_pending defers the real teardown until
 * the emit depth returns to 0. */

// Add event listener
static void add_event_listener_ex(JSContext* ctx, JSRTProcessState* st, const char* event_name,
                                  JSValue callback, int once) {
  JSRTProcessListener* listener = malloc(sizeof(JSRTProcessListener));
  if (!listener)
    return;

  listener->event_name = strdup(event_name);
  listener->callback = JS_DupValue(ctx, callback);
  listener->next = st->listeners;
  listener->removed = 0;
  listener->in_emit = 0;
  listener->once = once;
  st->listeners = listener;

  JSRT_Debug("Added event listener for '%s'", event_name);
}

static void add_event_listener(JSContext* ctx, JSRTProcessState* st, const char* event_name, JSValue callback) {
  add_event_listener_ex(ctx, st, event_name, callback, 0);
}

// Deferred cleanup: remove listeners marked as removed when emit depth is 0
static void cleanup_removed_listeners(JSContext* ctx, JSRTProcessState* st) {
  if (st->emit_depth > 0)
    return;

  JSRTProcessListener** current = &st->listeners;
  while (*current) {
    JSRTProcessListener* listener = *current;
    if (listener->removed && listener->in_emit == 0) {
      *current = listener->next;
      free(listener->event_name);
      JS_FreeValue(ctx, listener->callback);
      free(listener);
    } else {
      current = &listener->next;
    }
  }
}

// Emit event to all listeners
// Fix C-7: Use deferred removal to prevent use-after-free when JS callbacks
// call removeListener during emit iteration.
static bool emit_event(JSContext* ctx, const char* event_name, int argc, JSValueConst* argv) {
  JSRTProcessState* st = jsrt_process_state_get(ctx);
  if (!st) {
    return false;
  }

  bool emitted = false;
  st->emit_depth++;

  JSRTProcessListener* listener = st->listeners;
  while (listener) {
    /* Save next pointer BEFORE calling JS, because the callback may
     * remove this or other listeners, corrupting the list. */
    JSRTProcessListener* next = listener->next;

    /* Defensive: a reentrant cleanup (process.exit() from within an exit
     * listener, or a uv signal callback during emit) may have freed this
     * listener while we were inside JS_Call.  Never dereference a possibly
     * freed event_name.  A pending cleanup marks all listeners removed. */
    if (listener->removed || !listener->event_name) {
      listener = next;
      continue;
    }

    if (strcmp(listener->event_name, event_name) == 0 && JS_IsFunction(ctx, listener->callback)) {
      listener->in_emit++;
      /* in_emit protects this listener from deferred cleanup, but a full
       * reentrant jsrt_process_cleanup_events() is deferred via the guard
       * below, so `listener` stays alive across JS_Call. */
      JSValue result = JS_Call(ctx, listener->callback, JS_UNDEFINED, argc, argv);
      if (JS_IsException(result)) {
        JSRT_Debug("Error in event listener for '%s'", event_name);
        // Node semantics: an exception thrown by an event listener is an
        // uncaught exception. Route it through process.uncaughtException
        // (uncaughtExceptionMonitor first) so user handlers see it; when
        // nothing handles it, the default print path runs. js_std_dump_error
        // alone would swallow the event and never reach a listener.
        JSValue e = JS_GetException(ctx);
        bool handled = jsrt_process_emit_uncaught_exception(ctx, e);
        if (!handled) {
          // No uncaughtException handler parked this value, so route it
          // to the deferred runtime cleanup print path. Without this, the
          // exception is dropped silently (e.g. an 'exit' listener that
          // throws) and never reaches JSRT_RuntimeProcessUnhandledExceptionValues.
          JSRT_Runtime* jsrt_rt = (JSRT_Runtime*)JS_GetRuntimeOpaque(JS_GetRuntime(ctx));
          if (jsrt_rt) {
            JSRT_RuntimeAddExceptionValue(jsrt_rt, e);
          } else {
            js_std_dump_error_value(ctx, e);
          }
          /* Node exits with code 1 when an uncaught exception was not handled. */
          jsrt_process_set_exit_code_internal(ctx, 1);
        } else {
          JS_FreeValue(ctx, e);
        }
      }
      JS_FreeValue(ctx, result);
      /* process.once(): mark the listener removed after it has run once.
       * Deferred removal (cleanup_removed_listeners) keeps this iteration safe. */
      if (listener->once) listener->removed = 1;
      /* Only touch in_emit if cleanup has not torn everything down. */
      if (!st->cleanup_pending && st->listeners != NULL)
        listener->in_emit--;
      emitted = true;
    }
    listener = next;
  }

  st->emit_depth--;
  /* If a reentrant cleanup was requested while emitting, run it now that no
   * listener is being walked. */
  if (st->emit_depth == 0 && st->cleanup_pending) {
    st->cleanup_pending = 0;
    jsrt_process_cleanup_events(ctx);
    return emitted;
  }
  cleanup_removed_listeners(ctx, st);

  return emitted;
}

// Check if event has listeners
static bool has_listeners(JSRTProcessState* st, const char* event_name) {
  JSRTProcessListener* listener = st->listeners;
  while (listener) {
    if (strcmp(listener->event_name, event_name) == 0) {
      return true;
    }
    listener = listener->next;
  }
  return false;
}

// process.once(event, callback) — run the listener at most once.
JSValue js_process_once_events(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_UNDEFINED;
  }

  const char* event_name = JS_ToCString(ctx, argv[0]);
  if (!event_name) {
    return JS_EXCEPTION;
  }

  JSValue callback = argv[1];
  if (!JS_IsFunction(ctx, callback)) {
    JS_FreeCString(ctx, event_name);
    return JS_ThrowTypeError(ctx, "Callback must be a function");
  }

  JSRTProcessState* st = jsrt_process_state_get(ctx);
  if (st) {
    add_event_listener_ex(ctx, st, event_name, callback, 1);
  }
  JS_FreeCString(ctx, event_name);

  return JS_DupValue(ctx, this_val);  // Return process for chaining
}

// process.on(event, callback)
JSValue js_process_on_events(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_UNDEFINED;
  }

  const char* event_name = JS_ToCString(ctx, argv[0]);
  if (!event_name) {
    return JS_EXCEPTION;
  }

  JSValue callback = argv[1];
  if (!JS_IsFunction(ctx, callback)) {
    JS_FreeCString(ctx, event_name);
    return JS_ThrowTypeError(ctx, "Callback must be a function");
  }

  JSRTProcessState* st = jsrt_process_state_get(ctx);
  if (st) {
    add_event_listener(ctx, st, event_name, callback);
  }
  JS_FreeCString(ctx, event_name);

  return JS_DupValue(ctx, this_val);  // Return process for chaining
}

// process.emit(event, ...args)
JSValue js_process_emit_events(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }

  const char* event_name = JS_ToCString(ctx, argv[0]);
  if (!event_name) {
    return JS_EXCEPTION;
  }

  bool emitted = emit_event(ctx, event_name, argc - 1, argv + 1);
  JS_FreeCString(ctx, event_name);

  return JS_NewBool(ctx, emitted);
}

// process.removeListener(event, callback)
JSValue js_process_remove_listener(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_UNDEFINED;
  }

  const char* event_name = JS_ToCString(ctx, argv[0]);
  if (!event_name) {
    return JS_EXCEPTION;
  }

  JSValue callback = argv[1];
  if (!JS_IsFunction(ctx, callback)) {
    JS_FreeCString(ctx, event_name);
    return JS_ThrowTypeError(ctx, "Callback must be a function");
  }

  // Remove the listener from this runtime's list
  JSRTProcessState* st = jsrt_process_state_get(ctx);
  if (st) {
    JSRTProcessListener** current = &st->listeners;
    while (*current) {
      JSRTProcessListener* listener = *current;
      if (strcmp(listener->event_name, event_name) == 0) {
        // Compare JS values by reference
        bool is_equal = JS_StrictEq(ctx, listener->callback, callback);

        if (is_equal) {
          // Mark as removed instead of immediate free to prevent UAF during emit.
          // Actual free happens in cleanup_removed_listeners() when emit depth is 0.
          listener->removed = 1;

          JSRT_Debug("Removed event listener for '%s'", event_name);
          break;
        }
      }
      current = &listener->next;
    }
  }

  JS_FreeCString(ctx, event_name);
  return JS_DupValue(ctx, this_val);  // Return process for chaining
}

// Emit 'exit' event
void jsrt_process_emit_exit(JSContext* ctx, int exit_code) {
  JSRT_Debug("Emitting 'exit' event with code %d", exit_code);

  JSValue code_val = JS_NewInt32(ctx, exit_code);
  emit_event(ctx, "exit", 1, &code_val);
  JS_FreeValue(ctx, code_val);
}

// Emit 'beforeExit' event
void jsrt_process_emit_before_exit(JSContext* ctx, int exit_code) {
  JSRT_Debug("Emitting 'beforeExit' event with code %d", exit_code);

  JSValue code_val = JS_NewInt32(ctx, exit_code);
  emit_event(ctx, "beforeExit", 1, &code_val);
  JS_FreeValue(ctx, code_val);
}

// process.emitWarning(warning[, options])
JSValue js_process_emit_warning(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "warning argument is required");
  }

  // Create warning object
  JSValue warning_obj = JS_NewObject(ctx);

  // Handle string or Error object
  if (JS_IsString(argv[0])) {
    const char* message = JS_ToCString(ctx, argv[0]);
    JS_SetPropertyStr(ctx, warning_obj, "message", JS_NewString(ctx, message));
    JS_SetPropertyStr(ctx, warning_obj, "name", JS_NewString(ctx, "Warning"));
    JS_FreeCString(ctx, message);
  } else if (JS_IsError(ctx, argv[0])) {
    // Copy properties from error object
    JSValue msg = JS_GetPropertyStr(ctx, argv[0], "message");
    JSValue name = JS_GetPropertyStr(ctx, argv[0], "name");
    JS_SetPropertyStr(ctx, warning_obj, "message", msg);
    JS_SetPropertyStr(ctx, warning_obj, "name", name);
  } else {
    JS_FreeValue(ctx, warning_obj);
    return JS_ThrowTypeError(ctx, "warning must be a string or Error");
  }

  // Parse optional type, code arguments
  if (argc >= 2 && JS_IsString(argv[1])) {
    const char* type = JS_ToCString(ctx, argv[1]);
    JS_SetPropertyStr(ctx, warning_obj, "name", JS_NewString(ctx, type));
    JS_FreeCString(ctx, type);
  }

  if (argc >= 3 && JS_IsString(argv[2])) {
    const char* code = JS_ToCString(ctx, argv[2]);
    JS_SetPropertyStr(ctx, warning_obj, "code", JS_NewString(ctx, code));
    JS_FreeCString(ctx, code);
  }

  JSRT_Debug("Emitting warning");

  // Emit 'warning' event
  bool handled = emit_event(ctx, "warning", 1, &warning_obj);

  // If no listeners, print to stderr (default behavior)
  if (!handled) {
    JSValue msg = JS_GetPropertyStr(ctx, warning_obj, "message");
    const char* message = JS_ToCString(ctx, msg);
    fprintf(stderr, "(node) Warning: %s\n", message);
    JS_FreeCString(ctx, message);
    JS_FreeValue(ctx, msg);
  }

  JS_FreeValue(ctx, warning_obj);
  return JS_UNDEFINED;
}

// Emit 'uncaughtException' event
bool jsrt_process_emit_uncaught_exception(JSContext* ctx, JSValue error) {
  JSRT_Debug("Emitting 'uncaughtException' event");

  // Check if capture callback is set
  JSRTProcessState* st = jsrt_process_state_get(ctx);
  if (st && !JS_IsUndefined(st->uncaught_capture)) {
    JSValue result = JS_Call(ctx, st->uncaught_capture, JS_UNDEFINED, 1, &error);
    JS_FreeValue(ctx, result);
    return true;  // Handled by capture callback
  }

  // Emit uncaughtExceptionMonitor first (for logging/telemetry)
  emit_event(ctx, "uncaughtExceptionMonitor", 1, &error);

  // Emit uncaughtException event
  bool handled = emit_event(ctx, "uncaughtException", 1, &error);

  if (!handled) {
    // The exception is NOT handled. Do NOT print here: the caller that
    // retained this value (timer/immediate callbacks) parks it in
    // JSRT_RuntimeAddExceptionValue, and JSRT_RuntimeProcessUnhandledExceptionValues
    // prints it exactly once when the loop drains. Printing here as well
    // would emit the same error twice. Just report "unhandled" so the
    // caller knows to park the value for the deferred print path.
    JSRT_Debug("uncaughtException not handled; value is deferred to the runtime cleanup print");
  }

  return handled;
}

// Emit 'unhandledRejection' event
bool jsrt_process_emit_unhandled_rejection(JSContext* ctx, JSValue reason, JSValue promise) {
  JSRT_Debug("Emitting 'unhandledRejection' event");

  JSValueConst argv[2] = {reason, promise};
  bool handled = emit_event(ctx, "unhandledRejection", 2, argv);

  if (!handled) {
    // Default behavior: print warning
    fprintf(stderr, "(node) UnhandledPromiseRejectionWarning: ");
    // Print the rejection reason itself — there is no pending exception here,
    // so js_std_dump_error() would print "[uninitialized]" instead of the message.
    JSValue msg = JS_GetPropertyStr(ctx, reason, "message");
    if (!JS_IsUndefined(msg) && !JS_IsException(msg)) {
      const char* str = JS_ToCString(ctx, msg);
      fprintf(stderr, "%s\n", str ? str : "Unknown error");
      JS_FreeCString(ctx, str);
    } else {
      const char* str = JS_ToCString(ctx, reason);
      fprintf(stderr, "%s\n", str ? str : "Unknown error");
      JS_FreeCString(ctx, str);
    }
    if (!JS_IsException(msg)) JS_FreeValue(ctx, msg);
  }

  return handled;
}

// Emit 'rejectionHandled' event
void jsrt_process_emit_rejection_handled(JSContext* ctx, JSValue promise) {
  JSRT_Debug("Emitting 'rejectionHandled' event");
  emit_event(ctx, "rejectionHandled", 1, &promise);
}

// process.setUncaughtExceptionCaptureCallback(fn)
JSValue js_process_set_uncaught_exception_capture(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRTProcessState* st = jsrt_process_state_get(ctx);
  if (!st) {
    return JS_ThrowInternalError(ctx, "process state unavailable");
  }

  // Check if there are already uncaughtException listeners
  if (!JS_IsNull(argv[0]) && !JS_IsUndefined(argv[0]) && has_listeners(st, "uncaughtException")) {
    return JS_ThrowInternalError(ctx, "Cannot set uncaught exception capture callback when handlers are already set");
  }

  // Free old callback
  if (!JS_IsUndefined(st->uncaught_capture)) {
    JS_FreeValue(ctx, st->uncaught_capture);
    st->uncaught_capture = JS_UNDEFINED;
  }

  // Set new callback
  if (JS_IsNull(argv[0]) || JS_IsUndefined(argv[0])) {
    // Clear callback
    st->uncaught_capture = JS_UNDEFINED;
  } else if (JS_IsFunction(ctx, argv[0])) {
    st->uncaught_capture = JS_DupValue(ctx, argv[0]);
  } else {
    return JS_ThrowTypeError(ctx, "Callback must be a function or null");
  }

  return JS_UNDEFINED;
}

// process.hasUncaughtExceptionCaptureCallback()
JSValue js_process_has_uncaught_exception_capture(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRTProcessState* st = jsrt_process_state_get(ctx);
  return JS_NewBool(ctx, st && !JS_IsUndefined(st->uncaught_capture));
}

// Setup event system for process object
void jsrt_process_setup_events(JSContext* ctx, JSValue process_obj) {
  /* The listener list and capture callback live in the per-runtime state; the
   * process object itself is owned by st->module_obj (see module.c). */
  JSRTProcessState* st = jsrt_process_state_get(ctx);
  if (!st) {
    return;
  }

  JSRT_Debug("Process event system initialized");
}

// Cleanup event system
void jsrt_process_cleanup_events(JSContext* ctx) {
  JSRTProcessState* st = jsrt_process_state_get(ctx);
  if (!st) {
    return;
  }

  /* Reentrancy guard: if we are inside emit_event() (e.g. process.exit() called
   * from an exit listener, or a signal callback fired during emit), freeing the
   * listeners here would leave emit_event walking freed memory.  Defer the
   * teardown: mark every listener removed (so emit skips it) and let emit_event
   * call us again once its depth unwinds to 0. */
  if (st->emit_depth > 0) {
    JSRTProcessListener* l = st->listeners;
    while (l) {
      l->removed = 1;
      l = l->next;
    }
    st->cleanup_pending = 1;
    JSRT_Debug("Process event cleanup deferred (emit in progress)");
    return;
  }

  // Free all event listeners
  JSRTProcessListener* listener = st->listeners;
  while (listener) {
    JSRTProcessListener* next = listener->next;
    free(listener->event_name);
    if (ctx) {
      JS_FreeValue(ctx, listener->callback);
    }
    free(listener);
    listener = next;
  }
  st->listeners = NULL;
  st->cleanup_pending = 0;

  // Free capture callback
  if (ctx && !JS_IsUndefined(st->uncaught_capture)) {
    JS_FreeValue(ctx, st->uncaught_capture);
    st->uncaught_capture = JS_UNDEFINED;
  }

  JSRT_Debug("Process event system cleaned up");
}

// Initialize events module
void jsrt_process_init_events(void) {
  /* The per-runtime state is allocated on demand by jsrt_process_state_get();
   * nothing to initialize process-wide. */
  JSRT_Debug("Process events module initialized");
}
