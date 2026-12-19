#include "event.h"

#include <quickjs.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../util/debug.h"
#include "../util/jsutils.h"
#include "../util/list.h"
#include "performance.h"

// Forward declare class IDs
__thread JSClassID JSRT_EventClassID;
__thread JSClassID JSRT_EventTargetClassID;

// Event implementation
//
// CustomEvent reuses the same class ID and opaque struct as Event so that the
// existing dispatch logic (which looks up the Event opaque pointer via
// JSRT_EventClassID) keeps working transparently for CustomEvent instances.
// The `detail` field is only meaningful for CustomEvent; plain Event instances
// keep it as JS_NULL.
typedef struct {
  char* type;
  JSValue target;
  JSValue currentTarget;
  bool bubbles;
  bool cancelable;
  bool defaultPrevented;
  bool stopPropagationFlag;
  bool stopImmediatePropagationFlag;
  bool composed;       // composed flag (constructor option, default false)
  int eventPhase;      // 0=NONE, 1=CAPTURING, 2=AT_TARGET, 3=BUBBLING
  double timeStamp;    // creation time (ms, performance.now()-style clock)
  JSValue detail;      // CustomEvent detail (JS_NULL for plain Event)
} JSRT_Event;

static void JSRT_EventFinalize(JSRuntime* rt, JSValue val) {
  JSRT_Event* event = JS_GetOpaque(val, JSRT_EventClassID);
  if (event) {
    free(event->type);
    if (!JS_IsUndefined(event->target)) {
      JS_FreeValueRT(rt, event->target);
    }
    if (!JS_IsUndefined(event->currentTarget)) {
      JS_FreeValueRT(rt, event->currentTarget);
    }
    JS_FreeValueRT(rt, event->detail);
    free(event);
  }
}

static JSClassDef JSRT_EventClass = {
    .class_name = "Event",
    .finalizer = JSRT_EventFinalize,
};

static JSValue JSRT_EventConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "Event constructor requires at least 1 argument");
  }

  const char* type = JS_ToCString(ctx, argv[0]);
  if (!type) {
    return JS_EXCEPTION;
  }

  JSRT_Event* event = malloc(sizeof(JSRT_Event));
  event->type = strdup(type);
  event->target = JS_UNDEFINED;
  event->currentTarget = JS_UNDEFINED;
  event->bubbles = false;
  event->cancelable = false;
  event->defaultPrevented = false;
  event->stopPropagationFlag = false;
  event->stopImmediatePropagationFlag = false;
  event->composed = false;
  event->eventPhase = 0;  // NONE
  event->timeStamp = JSRT_PerformanceNowMs();
  event->detail = JS_NULL;

  // Handle eventInit parameter
  if (argc >= 2 && JS_IsObject(argv[1])) {
    JSValue bubbles = JS_GetPropertyStr(ctx, argv[1], "bubbles");
    if (!JS_IsUndefined(bubbles)) {
      event->bubbles = JS_ToBool(ctx, bubbles);
      JS_FreeValue(ctx, bubbles);
    }

    JSValue cancelable = JS_GetPropertyStr(ctx, argv[1], "cancelable");
    if (!JS_IsUndefined(cancelable)) {
      event->cancelable = JS_ToBool(ctx, cancelable);
      JS_FreeValue(ctx, cancelable);
    }

    JSValue composed = JS_GetPropertyStr(ctx, argv[1], "composed");
    if (!JS_IsUndefined(composed)) {
      event->composed = JS_ToBool(ctx, composed);
      JS_FreeValue(ctx, composed);
    }
  }

  JSValue obj = JS_NewObjectClass(ctx, JSRT_EventClassID);
  JS_SetOpaque(obj, event);

  JS_FreeCString(ctx, type);
  return obj;
}

static JSValue JSRT_EventGetType(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Event* event = JS_GetOpaque2(ctx, this_val, JSRT_EventClassID);
  if (!event) {
    return JS_EXCEPTION;
  }
  return JS_NewString(ctx, event->type);
}

static JSValue JSRT_EventGetTarget(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Event* event = JS_GetOpaque2(ctx, this_val, JSRT_EventClassID);
  if (!event) {
    return JS_EXCEPTION;
  }
  return JS_DupValue(ctx, event->target);
}

static JSValue JSRT_EventGetCurrentTarget(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Event* event = JS_GetOpaque2(ctx, this_val, JSRT_EventClassID);
  if (!event) {
    return JS_EXCEPTION;
  }
  return JS_DupValue(ctx, event->currentTarget);
}

static JSValue JSRT_EventGetBubbles(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Event* event = JS_GetOpaque2(ctx, this_val, JSRT_EventClassID);
  if (!event) {
    return JS_EXCEPTION;
  }
  return JS_NewBool(ctx, event->bubbles);
}

static JSValue JSRT_EventGetCancelable(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Event* event = JS_GetOpaque2(ctx, this_val, JSRT_EventClassID);
  if (!event) {
    return JS_EXCEPTION;
  }
  return JS_NewBool(ctx, event->cancelable);
}

static JSValue JSRT_EventGetDefaultPrevented(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Event* event = JS_GetOpaque2(ctx, this_val, JSRT_EventClassID);
  if (!event) {
    return JS_EXCEPTION;
  }
  return JS_NewBool(ctx, event->defaultPrevented);
}

static JSValue JSRT_EventPreventDefault(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Event* event = JS_GetOpaque2(ctx, this_val, JSRT_EventClassID);
  if (!event) {
    return JS_EXCEPTION;
  }
  if (event->cancelable) {
    event->defaultPrevented = true;
  }
  return JS_UNDEFINED;
}

static JSValue JSRT_EventStopPropagation(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Event* event = JS_GetOpaque2(ctx, this_val, JSRT_EventClassID);
  if (!event) {
    return JS_EXCEPTION;
  }
  event->stopPropagationFlag = true;
  return JS_UNDEFINED;
}

static JSValue JSRT_EventStopImmediatePropagation(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Event* event = JS_GetOpaque2(ctx, this_val, JSRT_EventClassID);
  if (!event) {
    return JS_EXCEPTION;
  }
  event->stopPropagationFlag = true;
  event->stopImmediatePropagationFlag = true;
  return JS_UNDEFINED;
}

// --- Additional Event accessors (composed, eventPhase, isTrusted,
// timeStamp, returnValue, cancelBubble, srcElement) and methods
// (composedPath, initEvent) required by the DOM Standard. ---

static JSValue JSRT_EventGetComposed(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Event* event = JS_GetOpaque2(ctx, this_val, JSRT_EventClassID);
  if (!event) {
    return JS_EXCEPTION;
  }
  return JS_NewBool(ctx, event->composed);
}

static JSValue JSRT_EventGetEventPhase(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Event* event = JS_GetOpaque2(ctx, this_val, JSRT_EventClassID);
  if (!event) {
    return JS_EXCEPTION;
  }
  return JS_NewInt32(ctx, event->eventPhase);
}

// isTrusted is always false in this runtime: events are only ever created by
// script (dispatchEvent) and never by the user agent.
static JSValue JSRT_EventGetIsTrusted(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Event* event = JS_GetOpaque2(ctx, this_val, JSRT_EventClassID);
  if (!event) {
    return JS_EXCEPTION;
  }
  return JS_NewBool(ctx, false);
}

static JSValue JSRT_EventGetTimeStamp(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Event* event = JS_GetOpaque2(ctx, this_val, JSRT_EventClassID);
  if (!event) {
    return JS_EXCEPTION;
  }
  return JS_NewFloat64(ctx, event->timeStamp);
}

// returnValue is the inverse of defaultPrevented (true unless preventDefault
// cancelled the event).
static JSValue JSRT_EventGetReturnValue(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Event* event = JS_GetOpaque2(ctx, this_val, JSRT_EventClassID);
  if (!event) {
    return JS_EXCEPTION;
  }
  return JS_NewBool(ctx, !event->defaultPrevented);
}

// cancelBubble is an alias for the stop propagation flag (getter/setter).
static JSValue JSRT_EventGetCancelBubble(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Event* event = JS_GetOpaque2(ctx, this_val, JSRT_EventClassID);
  if (!event) {
    return JS_EXCEPTION;
  }
  return JS_NewBool(ctx, event->stopPropagationFlag);
}

static JSValue JSRT_EventSetCancelBubble(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Event* event = JS_GetOpaque2(ctx, this_val, JSRT_EventClassID);
  if (!event) {
    return JS_EXCEPTION;
  }
  if (argc >= 1 && JS_ToBool(ctx, argv[0])) {
    event->stopPropagationFlag = true;
  }
  return JS_UNDEFINED;
}

// srcElement is an alias for target.
static JSValue JSRT_EventGetSrcElement(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Event* event = JS_GetOpaque2(ctx, this_val, JSRT_EventClassID);
  if (!event) {
    return JS_EXCEPTION;
  }
  return JS_DupValue(ctx, event->target);
}

// composedPath() returns the event's path. With no DOM tree there is only the
// target, but the standard requires returning a fresh empty array when the
// event is not being dispatched.
static JSValue JSRT_EventComposedPath(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Event* event = JS_GetOpaque2(ctx, this_val, JSRT_EventClassID);
  if (!event) {
    return JS_EXCEPTION;
  }
  // When not dispatching (eventPhase == NONE) return an empty array per spec.
  JSValue arr = JS_NewArray(ctx);
  if (event->eventPhase != 0 && !JS_IsUndefined(event->target)) {
    JS_DefinePropertyValueUint32(ctx, arr, 0, JS_DupValue(ctx, event->target), JS_PROP_C_W_E);
  }
  return arr;
}

// initEvent(type, bubbles, cancelable) - deprecated but retained for legacy
// compatibility.
static JSValue JSRT_EventInitEvent(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Event* event = JS_GetOpaque2(ctx, this_val, JSRT_EventClassID);
  if (!event) {
    return JS_EXCEPTION;
  }
  if (argc >= 1 && !JS_IsUndefined(argv[0])) {
    const char* type = JS_ToCString(ctx, argv[0]);
    if (!type) {
      return JS_EXCEPTION;
    }
    free(event->type);
    event->type = strdup(type);
    JS_FreeCString(ctx, type);
  }
  if (argc >= 2) {
    event->bubbles = JS_ToBool(ctx, argv[1]);
  }
  if (argc >= 3) {
    event->cancelable = JS_ToBool(ctx, argv[2]);
  }
  return JS_UNDEFINED;
}

// CustomEvent implementation
//
// CustomEvent inherits from Event. It shares JSRT_EventClassID (and the
// JSRT_Event opaque struct) with Event so that dispatchEvent and all the Event
// accessors keep working. The CustomEvent-ness is achieved purely through the
// prototype chain: CustomEvent.prototype inherits from Event.prototype and
// adds the `detail` getter and `initCustomEvent` method.

static JSValue JSRT_CustomEventConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "CustomEvent constructor requires at least 1 argument");
  }

  const char* type = JS_ToCString(ctx, argv[0]);
  if (!type) {
    return JS_EXCEPTION;
  }

  JSRT_Event* event = malloc(sizeof(JSRT_Event));
  if (!event) {
    JS_FreeCString(ctx, type);
    return JS_ThrowOutOfMemory(ctx);
  }
  event->type = strdup(type);
  if (!event->type) {
    JS_FreeCString(ctx, type);
    free(event);
    return JS_ThrowOutOfMemory(ctx);
  }
  event->target = JS_UNDEFINED;
  event->currentTarget = JS_UNDEFINED;
  event->bubbles = false;
  event->cancelable = false;
  event->defaultPrevented = false;
  event->stopPropagationFlag = false;
  event->stopImmediatePropagationFlag = false;
  event->composed = false;
  event->eventPhase = 0;  // NONE
  event->timeStamp = JSRT_PerformanceNowMs();
  event->detail = JS_NULL;

  JS_FreeCString(ctx, type);

  // Handle CustomEventInit dictionary: { detail, bubbles, cancelable, composed }
  if (argc >= 2 && JS_IsObject(argv[1])) {
    JSValue bubbles = JS_GetPropertyStr(ctx, argv[1], "bubbles");
    if (!JS_IsUndefined(bubbles)) {
      event->bubbles = JS_ToBool(ctx, bubbles);
    }
    JS_FreeValue(ctx, bubbles);

    JSValue cancelable = JS_GetPropertyStr(ctx, argv[1], "cancelable");
    if (!JS_IsUndefined(cancelable)) {
      event->cancelable = JS_ToBool(ctx, cancelable);
    }
    JS_FreeValue(ctx, cancelable);

    JSValue composed = JS_GetPropertyStr(ctx, argv[1], "composed");
    if (!JS_IsUndefined(composed)) {
      event->composed = JS_ToBool(ctx, composed);
    }
    JS_FreeValue(ctx, composed);

    JSValue detail = JS_GetPropertyStr(ctx, argv[1], "detail");
    if (!JS_IsUndefined(detail)) {
      // Default value is null; only store a real value when provided.
      event->detail = JS_DupValue(ctx, detail);
    }
    JS_FreeValue(ctx, detail);
  }

  JSValue obj = JS_NewObjectClass(ctx, JSRT_EventClassID);
  if (JS_IsException(obj)) {
    JS_FreeValue(ctx, event->detail);
    free(event->type);
    free(event);
    return JS_EXCEPTION;
  }
  JS_SetOpaque(obj, event);

  // JS_NewObjectClass uses the class prototype (Event.prototype) as the
  // [[Prototype]]. Override it with CustomEvent.prototype (resolved through
  // new_target) so the instance exposes the `detail` getter and
  // `initCustomEvent`, while still inheriting all Event behaviour.
  JSValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
  if (JS_IsObject(proto)) {
    JS_SetPrototype(ctx, obj, proto);
  }
  JS_FreeValue(ctx, proto);

  return obj;
}

static JSValue JSRT_CustomEventGetDetail(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Event* event = JS_GetOpaque2(ctx, this_val, JSRT_EventClassID);
  if (!event) {
    return JS_EXCEPTION;
  }
  return JS_DupValue(ctx, event->detail);
}

// initCustomEvent(type, bubbles, cancelable, detail) - deprecated but kept for
// spec/legacy compatibility.
static JSValue JSRT_CustomEventInitCustomEvent(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Event* event = JS_GetOpaque2(ctx, this_val, JSRT_EventClassID);
  if (!event) {
    return JS_EXCEPTION;
  }

  if (argc >= 1 && !JS_IsUndefined(argv[0])) {
    const char* type = JS_ToCString(ctx, argv[0]);
    if (!type) {
      return JS_EXCEPTION;
    }
    free(event->type);
    event->type = strdup(type);
    JS_FreeCString(ctx, type);
  }

  if (argc >= 2) {
    event->bubbles = JS_ToBool(ctx, argv[1]);
  }
  if (argc >= 3) {
    event->cancelable = JS_ToBool(ctx, argv[2]);
  }
  if (argc >= 4 && !JS_IsUndefined(argv[3])) {
    JS_FreeValue(ctx, event->detail);
    event->detail = JS_DupValue(ctx, argv[3]);
  }

  return JS_UNDEFINED;
}

// EventTarget implementation
typedef struct JSRT_EventListener {
  char* type;
  JSValue callback;
  bool capture;
  bool once;
  bool passive;
  bool removed;      /* marked for removal during dispatch (deferred free) */
  bool dispatching;  /* callback currently on the stack */
  struct JSRT_EventListener* next;
} JSRT_EventListener;

typedef struct {
  JSRT_EventListener* listeners;
} JSRT_EventTarget;

static void JSRT_EventTargetFinalize(JSRuntime* rt, JSValue val) {
  JSRT_EventTarget* target = JS_GetOpaque(val, JSRT_EventTargetClassID);
  if (target) {
    JSRT_EventListener* listener = target->listeners;
    while (listener) {
      JSRT_EventListener* next = listener->next;
      free(listener->type);
      JS_FreeValueRT(rt, listener->callback);
      free(listener);
      listener = next;
    }
    free(target);
  }
}

static JSClassDef JSRT_EventTargetClass = {
    .class_name = "EventTarget",
    .finalizer = JSRT_EventTargetFinalize,
};

static JSValue JSRT_EventTargetConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  JSRT_EventTarget* target = malloc(sizeof(JSRT_EventTarget));
  target->listeners = NULL;

  JSValue obj = JS_NewObjectClass(ctx, JSRT_EventTargetClassID);
  JS_SetOpaque(obj, target);
  return obj;
}

static JSValue JSRT_EventTargetAddEventListener(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "addEventListener requires at least 2 arguments");
  }

  JSRT_EventTarget* target = JS_GetOpaque2(ctx, this_val, JSRT_EventTargetClassID);
  if (!target) {
    return JS_EXCEPTION;
  }

  const char* type = JS_ToCString(ctx, argv[0]);
  if (!type) {
    return JS_EXCEPTION;
  }

  if (!JS_IsFunction(ctx, argv[1])) {
    JS_FreeCString(ctx, type);
    return JS_ThrowTypeError(ctx, "Listener must be a function");
  }

  // Extract the AbortSignal (if any) from the options dictionary. When the
  // signal is already aborted the listener must not be added at all; when it is
  // not aborted we wire up an `abort` listener that removes this listener.
  JSValue signal = JS_UNDEFINED;
  if (argc >= 3 && JS_IsObject(argv[2])) {
    signal = JS_GetPropertyStr(ctx, argv[2], "signal");
    if (JS_IsUndefined(signal) || JS_IsNull(signal)) {
      JS_FreeValue(ctx, signal);
      signal = JS_UNDEFINED;
    }
  }

  if (!JS_IsUndefined(signal)) {
    JSValue aborted = JS_GetPropertyStr(ctx, signal, "aborted");
    bool is_aborted = JS_ToBool(ctx, aborted);
    JS_FreeValue(ctx, aborted);
    if (is_aborted) {
      // Signal already aborted: do not add the listener.
      JS_FreeValue(ctx, signal);
      JS_FreeCString(ctx, type);
      return JS_UNDEFINED;
    }
  }

  // Check if this exact listener already exists
  JSRT_EventListener* existing = target->listeners;
  while (existing) {
    if (strcmp(existing->type, type) == 0 && JS_VALUE_GET_PTR(existing->callback) == JS_VALUE_GET_PTR(argv[1])) {
      JS_FreeValue(ctx, signal);
      JS_FreeCString(ctx, type);
      return JS_UNDEFINED;  // Already exists, don't add duplicate
    }
    existing = existing->next;
  }

  JSRT_EventListener* listener = malloc(sizeof(JSRT_EventListener));
  listener->type = strdup(type);
  listener->callback = JS_DupValue(ctx, argv[1]);
  listener->capture = false;
  listener->once = false;
  listener->passive = false;
  listener->removed = false;
  listener->dispatching = false;

  // Handle options parameter
  if (argc >= 3) {
    if (JS_IsBool(argv[2])) {
      // Boolean useCapture (legacy)
      listener->capture = JS_ToBool(ctx, argv[2]);
    } else if (JS_IsObject(argv[2])) {
      JSValue capture = JS_GetPropertyStr(ctx, argv[2], "capture");
      if (!JS_IsUndefined(capture)) {
        listener->capture = JS_ToBool(ctx, capture);
        JS_FreeValue(ctx, capture);
      }

      JSValue once = JS_GetPropertyStr(ctx, argv[2], "once");
      if (!JS_IsUndefined(once)) {
        listener->once = JS_ToBool(ctx, once);
        JS_FreeValue(ctx, once);
      }

      JSValue passive = JS_GetPropertyStr(ctx, argv[2], "passive");
      if (!JS_IsUndefined(passive)) {
        listener->passive = JS_ToBool(ctx, passive);
        JS_FreeValue(ctx, passive);
      }
    }
  }

  // Add to end of list to maintain order (FIFO)
  listener->next = NULL;
  if (target->listeners == NULL) {
    target->listeners = listener;
  } else {
    JSRT_EventListener* current = target->listeners;
    while (current->next != NULL) {
      current = current->next;
    }
    current->next = listener;
  }

  // Wire up the AbortSignal: when it fires its `abort` event, remove the
  // listener we just registered. We define a tiny JS helper through JS_Eval so
  // the closure captures (target, type, callback) cleanly.
  if (!JS_IsUndefined(signal)) {
    const char* wire_src =
        "(function(target,type,cb,sig){"
        "sig.addEventListener('abort',function(){target.removeEventListener(type,cb);});"
        "})";
    JSValue wire_fn = jsrt_cached_fn(ctx, "signal_wire", wire_src, strlen(wire_src), "<signal-wire>");
    if (JS_IsFunction(ctx, wire_fn)) {
      JSValue wire_args[4] = {JS_DupValue(ctx, this_val), JS_DupValue(ctx, argv[0]), JS_DupValue(ctx, argv[1]),
                              JS_DupValue(ctx, signal)};
      JSValue wire_ret = JS_Call(ctx, wire_fn, JS_UNDEFINED, 4, wire_args);
      // Swallow any error from a signal that does not implement EventTarget.
      JS_Throw(ctx, JS_NULL);  // clear pending exception if any
      JS_FreeValue(ctx, wire_ret);
      for (int i = 0; i < 4; i++) {
        JS_FreeValue(ctx, wire_args[i]);
      }
    }
    JS_FreeValue(ctx, wire_fn);
  }

  JS_FreeValue(ctx, signal);
  JS_FreeCString(ctx, type);
  return JS_UNDEFINED;
}

static JSValue JSRT_EventTargetRemoveEventListener(JSContext* ctx, JSValueConst this_val, int argc,
                                                   JSValueConst* argv) {
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "removeEventListener requires at least 2 arguments");
  }

  JSRT_EventTarget* target = JS_GetOpaque2(ctx, this_val, JSRT_EventTargetClassID);
  if (!target) {
    return JS_EXCEPTION;
  }

  const char* type = JS_ToCString(ctx, argv[0]);
  if (!type) {
    return JS_EXCEPTION;
  }

  JSRT_EventListener* prev = NULL;
  JSRT_EventListener* current = target->listeners;

  while (current) {
    if (strcmp(current->type, type) == 0 && JS_VALUE_GET_PTR(current->callback) == JS_VALUE_GET_PTR(argv[1])) {
      // If this listener is currently being dispatched, defer the free to the
      // dispatch loop (which holds a pointer to it). Marking alone prevents a
      // use-after-free when a callback removes itself (e.g. once/abort wiring).
      if (current->dispatching) {
        current->removed = true;
      } else {
        if (prev) {
          prev->next = current->next;
        } else {
          target->listeners = current->next;
        }
        free(current->type);
        JS_FreeValue(ctx, current->callback);
        free(current);
      }
      break;
    }
    prev = current;
    current = current->next;
  }

  JS_FreeCString(ctx, type);
  return JS_UNDEFINED;
}

static JSValue JSRT_EventTargetDispatchEvent(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "dispatchEvent requires 1 argument");
  }

  JSRT_EventTarget* target = JS_GetOpaque2(ctx, this_val, JSRT_EventTargetClassID);
  if (!target) {
    return JS_EXCEPTION;
  }

  JSRT_Event* event = JS_GetOpaque2(ctx, argv[0], JSRT_EventClassID);
  if (!event) {
    return JS_ThrowTypeError(ctx, "Argument must be an Event");
  }

  // Set event target if not already set
  if (JS_IsUndefined(event->target)) {
    event->target = JS_DupValue(ctx, this_val);
  }
  event->currentTarget = JS_DupValue(ctx, this_val);
  // Without a DOM tree there is no capture/bubbling, so the event is always
  // AT_TARGET while being dispatched and returns to NONE afterwards.
  event->eventPhase = 2;  // AT_TARGET

  // Mark all listeners as dispatching. Any removeEventListener() call made
  // from within a callback will then only set `removed=true` instead of freeing
  // the node, so the linked list stays stable while we iterate it. We free the
  // marked nodes once dispatch completes.
  for (JSRT_EventListener* l = target->listeners; l; l = l->next) l->dispatching = true;

  JSRT_EventListener* listener = target->listeners;
  while (listener) {
    JSRT_EventListener* next = listener->next;
    if (!listener->removed && strcmp(listener->type, event->type) == 0) {
      // A once listener is logically removed as soon as it is invoked.
      if (listener->once) listener->removed = true;
      JSValue result = JS_Call(ctx, listener->callback, this_val, 1, argv);
      if (JS_IsException(result)) {
        JS_FreeValue(ctx, result);
        // Clean up deferred removals before returning.
        JSRT_EventListener* cur = target->listeners;
        JSRT_EventListener* prev = NULL;
        while (cur) {
          JSRT_EventListener* nx = cur->next;
          cur->dispatching = false;
          if (cur->removed) {
            if (prev) prev->next = nx; else target->listeners = nx;
            free(cur->type); JS_FreeValue(ctx, cur->callback); free(cur);
          } else prev = cur;
          cur = nx;
        }
        return JS_EXCEPTION;
      }
      JS_FreeValue(ctx, result);
      if (event->stopImmediatePropagationFlag) break;
    }
    listener = next;
  }

  // Sweep deferred removals and clear the dispatching flag.
  {
    JSRT_EventListener* cur = target->listeners;
    JSRT_EventListener* prev = NULL;
    while (cur) {
      JSRT_EventListener* nx = cur->next;
      cur->dispatching = false;
      if (cur->removed) {
        if (prev) prev->next = nx; else target->listeners = nx;
        free(cur->type); JS_FreeValue(ctx, cur->callback); free(cur);
      } else {
        prev = cur;
      }
      cur = nx;
    }
  }

  // Dispatch complete: clear the transient dispatch state.
  event->eventPhase = 0;  // NONE
  if (!JS_IsUndefined(event->currentTarget)) {
    JS_FreeValue(ctx, event->currentTarget);
    event->currentTarget = JS_UNDEFINED;
  }

  return JS_NewBool(ctx, !event->defaultPrevented);
}

// Setup function
void JSRT_RuntimeSetupStdEvent(JSRT_Runtime* rt) {
  JSContext* ctx = rt->ctx;

  JSRT_Debug("JSRT_RuntimeSetupStdEvent: initializing Event/EventTarget API");

  // Register Event class
  JS_NewClassID(&JSRT_EventClassID);
  JS_NewClass(rt->rt, JSRT_EventClassID, &JSRT_EventClass);

  JSValue event_proto = JS_NewObject(ctx);

  // Use property descriptors for getters
  JSValue get_type = JS_NewCFunction(ctx, JSRT_EventGetType, "get type", 0);
  JSValue get_target = JS_NewCFunction(ctx, JSRT_EventGetTarget, "get target", 0);
  JSValue get_currentTarget = JS_NewCFunction(ctx, JSRT_EventGetCurrentTarget, "get currentTarget", 0);
  JSValue get_bubbles = JS_NewCFunction(ctx, JSRT_EventGetBubbles, "get bubbles", 0);
  JSValue get_cancelable = JS_NewCFunction(ctx, JSRT_EventGetCancelable, "get cancelable", 0);
  JSValue get_defaultPrevented = JS_NewCFunction(ctx, JSRT_EventGetDefaultPrevented, "get defaultPrevented", 0);

  // Create atoms and remember to free them
  JSAtom type_atom = JS_NewAtom(ctx, "type");
  JSAtom target_atom = JS_NewAtom(ctx, "target");
  JSAtom currentTarget_atom = JS_NewAtom(ctx, "currentTarget");
  JSAtom bubbles_atom = JS_NewAtom(ctx, "bubbles");
  JSAtom cancelable_atom = JS_NewAtom(ctx, "cancelable");
  JSAtom defaultPrevented_atom = JS_NewAtom(ctx, "defaultPrevented");

  JS_DefinePropertyGetSet(ctx, event_proto, type_atom, get_type, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, event_proto, target_atom, get_target, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, event_proto, currentTarget_atom, get_currentTarget, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, event_proto, bubbles_atom, get_bubbles, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, event_proto, cancelable_atom, get_cancelable, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, event_proto, defaultPrevented_atom, get_defaultPrevented, JS_UNDEFINED,
                          JS_PROP_CONFIGURABLE);

  // Additional standard accessors.
  JSValue get_composed = JS_NewCFunction(ctx, JSRT_EventGetComposed, "get composed", 0);
  JSValue get_eventPhase = JS_NewCFunction(ctx, JSRT_EventGetEventPhase, "get eventPhase", 0);
  JSValue get_isTrusted = JS_NewCFunction(ctx, JSRT_EventGetIsTrusted, "get isTrusted", 0);
  JSValue get_timeStamp = JS_NewCFunction(ctx, JSRT_EventGetTimeStamp, "get timeStamp", 0);
  JSValue get_returnValue = JS_NewCFunction(ctx, JSRT_EventGetReturnValue, "get returnValue", 0);
  JSValue get_cancelBubble = JS_NewCFunction(ctx, JSRT_EventGetCancelBubble, "get cancelBubble", 0);
  JSValue set_cancelBubble = JS_NewCFunction(ctx, JSRT_EventSetCancelBubble, "set cancelBubble", 1);
  JSValue get_srcElement = JS_NewCFunction(ctx, JSRT_EventGetSrcElement, "get srcElement", 0);

  JSAtom composed_atom = JS_NewAtom(ctx, "composed");
  JSAtom eventPhase_atom = JS_NewAtom(ctx, "eventPhase");
  JSAtom isTrusted_atom = JS_NewAtom(ctx, "isTrusted");
  JSAtom timeStamp_atom = JS_NewAtom(ctx, "timeStamp");
  JSAtom returnValue_atom = JS_NewAtom(ctx, "returnValue");
  JSAtom cancelBubble_atom = JS_NewAtom(ctx, "cancelBubble");
  JSAtom srcElement_atom = JS_NewAtom(ctx, "srcElement");

  JS_DefinePropertyGetSet(ctx, event_proto, composed_atom, get_composed, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, event_proto, eventPhase_atom, get_eventPhase, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, event_proto, isTrusted_atom, get_isTrusted, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, event_proto, timeStamp_atom, get_timeStamp, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, event_proto, returnValue_atom, get_returnValue, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, event_proto, cancelBubble_atom, get_cancelBubble, set_cancelBubble,
                          JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, event_proto, srcElement_atom, get_srcElement, JS_UNDEFINED, JS_PROP_CONFIGURABLE);

  JS_FreeAtom(ctx, composed_atom);
  JS_FreeAtom(ctx, eventPhase_atom);
  JS_FreeAtom(ctx, isTrusted_atom);
  JS_FreeAtom(ctx, timeStamp_atom);
  JS_FreeAtom(ctx, returnValue_atom);
  JS_FreeAtom(ctx, cancelBubble_atom);
  JS_FreeAtom(ctx, srcElement_atom);

  // Free the atoms
  JS_FreeAtom(ctx, type_atom);
  JS_FreeAtom(ctx, target_atom);
  JS_FreeAtom(ctx, currentTarget_atom);
  JS_FreeAtom(ctx, bubbles_atom);
  JS_FreeAtom(ctx, cancelable_atom);
  JS_FreeAtom(ctx, defaultPrevented_atom);

  JS_SetPropertyStr(ctx, event_proto, "preventDefault",
                    JS_NewCFunction(ctx, JSRT_EventPreventDefault, "preventDefault", 0));
  JS_SetPropertyStr(ctx, event_proto, "stopPropagation",
                    JS_NewCFunction(ctx, JSRT_EventStopPropagation, "stopPropagation", 0));
  JS_SetPropertyStr(ctx, event_proto, "stopImmediatePropagation",
                    JS_NewCFunction(ctx, JSRT_EventStopImmediatePropagation, "stopImmediatePropagation", 0));
  JS_SetPropertyStr(ctx, event_proto, "composedPath",
                    JS_NewCFunction(ctx, JSRT_EventComposedPath, "composedPath", 0));
  JS_SetPropertyStr(ctx, event_proto, "initEvent",
                    JS_NewCFunction(ctx, JSRT_EventInitEvent, "initEvent", 3));

  JS_SetClassProto(ctx, JSRT_EventClassID, event_proto);

  JSValue event_ctor = JS_NewCFunction2(ctx, JSRT_EventConstructor, "Event", 2, JS_CFUNC_constructor, 0);
  // Connect Event.prototype to the class prototype object so that
  // Object.getPrototypeOf(new Event(...)) === Event.prototype. This is also
  // required so that CustomEvent.prototype can inherit from Event.prototype.
  JS_DefinePropertyValueStr(ctx, event_ctor, "prototype", JS_DupValue(ctx, event_proto),
                            JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
  JS_DefinePropertyValueStr(ctx, event_proto, "constructor", JS_DupValue(ctx, event_ctor),
                            JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
  // Event phase constants.
  JS_DefinePropertyValueStr(ctx, event_ctor, "NONE", JS_NewInt32(ctx, 0), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, event_ctor, "CAPTURING_PHASE", JS_NewInt32(ctx, 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, event_ctor, "AT_TARGET", JS_NewInt32(ctx, 2), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, event_ctor, "BUBBLING_PHASE", JS_NewInt32(ctx, 3), JS_PROP_C_W_E);
  JS_SetPropertyStr(ctx, rt->global, "Event", event_ctor);

  // Register EventTarget class
  JS_NewClassID(&JSRT_EventTargetClassID);
  JS_NewClass(rt->rt, JSRT_EventTargetClassID, &JSRT_EventTargetClass);

  JSValue event_target_proto = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, event_target_proto, "addEventListener",
                    JS_NewCFunction(ctx, JSRT_EventTargetAddEventListener, "addEventListener", 3));
  JS_SetPropertyStr(ctx, event_target_proto, "removeEventListener",
                    JS_NewCFunction(ctx, JSRT_EventTargetRemoveEventListener, "removeEventListener", 3));
  JS_SetPropertyStr(ctx, event_target_proto, "dispatchEvent",
                    JS_NewCFunction(ctx, JSRT_EventTargetDispatchEvent, "dispatchEvent", 1));

  JS_SetClassProto(ctx, JSRT_EventTargetClassID, event_target_proto);

  JSValue event_target_ctor =
      JS_NewCFunction2(ctx, JSRT_EventTargetConstructor, "EventTarget", 0, JS_CFUNC_constructor, 0);
  // Bind both directions: ctor.prototype <-> proto.constructor (required for ES6 extends
  // and `x.constructor === EventTarget` per Node/WHATWG).
  JS_SetConstructor(ctx, event_target_ctor, event_target_proto);
  JS_SetPropertyStr(ctx, rt->global, "EventTarget", event_target_ctor);

  // ===== CustomEvent =====
  // CustomEvent.prototype inherits from Event.prototype and adds the `detail`
  // getter plus the deprecated initCustomEvent method.
  JSValue custom_event_proto = JS_NewObject(ctx);
  // CustomEvent.prototype.__proto__ === Event.prototype
  JS_SetPrototype(ctx, custom_event_proto, event_proto);

  JSAtom detail_atom = JS_NewAtom(ctx, "detail");
  JS_DefinePropertyGetSet(ctx, custom_event_proto, detail_atom,
                          JS_NewCFunction(ctx, JSRT_CustomEventGetDetail, "get detail", 0), JS_UNDEFINED,
                          JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, detail_atom);

  JS_SetPropertyStr(ctx, custom_event_proto, "initCustomEvent",
                    JS_NewCFunction(ctx, JSRT_CustomEventInitCustomEvent, "initCustomEvent", 4));

  // CustomEvent.prototype[Symbol.toStringTag] = "CustomEvent"
  JSValue ce_global_obj = JS_GetGlobalObject(ctx);
  JSValue ce_symbol_obj = JS_GetPropertyStr(ctx, ce_global_obj, "Symbol");
  JSValue ce_to_string_tag = JS_GetPropertyStr(ctx, ce_symbol_obj, "toStringTag");
  JS_FreeValue(ctx, ce_symbol_obj);
  JS_FreeValue(ctx, ce_global_obj);
  JSAtom ce_to_string_tag_atom = JS_ValueToAtom(ctx, ce_to_string_tag);
  JS_DefinePropertyValue(ctx, custom_event_proto, ce_to_string_tag_atom, JS_NewString(ctx, "CustomEvent"),
                         JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, ce_to_string_tag_atom);
  JS_FreeValue(ctx, ce_to_string_tag);

  JSValue custom_event_ctor =
      JS_NewCFunction2(ctx, JSRT_CustomEventConstructor, "CustomEvent", 2, JS_CFUNC_constructor, 0);
  JS_DefinePropertyValueStr(ctx, custom_event_ctor, "prototype", JS_DupValue(ctx, custom_event_proto),
                            JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
  JS_DefinePropertyValueStr(ctx, custom_event_proto, "constructor", JS_DupValue(ctx, custom_event_ctor),
                            JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
  JS_SetPropertyStr(ctx, rt->global, "CustomEvent", custom_event_ctor);

  JSRT_Debug("Event/EventTarget API setup completed");
}