#include "events_internal.h"
#include "../../util/jsutils.h"

// Static listenerCount(emitter, eventName)
// Returns the number of listeners for the given event on the given emitter.
static JSValue js_events_listener_count_static(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_NewInt32(ctx, 0);
  }
  // Delegate to the instance method: emitter.listenerCount(eventName)
  // argv[0] = emitter, argv[1] = eventName
  return js_event_emitter_listener_count(ctx, argv[0], 1, &argv[1]);
}

// Static on(emitter, eventName) - returns an AsyncIterator that iterates over
// the events emitted on the given emitter for eventName.
static JSValue js_events_on(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "events.on requires emitter and eventName arguments");
  }

  // Build the async iterator using a JS factory for reliable Promise handling.
  const char* code =
      "(emitter, eventName) => {\n"
      "  const queue = [];\n"
      "  let pendingResolve = null;\n"
      "  emitter.on(eventName, function() {\n"
      "    const args = Array.prototype.slice.call(arguments);\n"
      "    if (pendingResolve) {\n"
      "      const resolve = pendingResolve;\n"
      "      pendingResolve = null;\n"
      "      resolve({ value: args, done: false });\n"
      "    } else {\n"
      "      queue.push(args);\n"
      "    }\n"
      "  });\n"
      "  return {\n"
      "    [Symbol.asyncIterator]() {\n"
      "      return {\n"
      "        next() {\n"
      "          if (queue.length > 0) {\n"
      "            return Promise.resolve({ value: queue.shift(), done: false });\n"
      "          }\n"
      "          return new Promise(function(resolve) { pendingResolve = resolve; });\n"
      "        }\n"
      "      };\n"
      "    }\n"
      "  };\n"
      "}";

  JSValue fn = jsrt_cached_fn(ctx, "events_on", code, strlen(code), "<events.on>");
  if (JS_IsException(fn)) {
    return fn;
  }

  JSValue result = JS_Call(ctx, fn, JS_UNDEFINED, 2, argv);
  JS_FreeValue(ctx, fn);

  return result;
}

// Initialize node:events module for CommonJS
JSValue JSRT_InitNodeEvents(JSContext* ctx) {
  // Create EventEmitter constructor first - this will be the main export
  JSValue EventEmitter =
      JS_NewCFunction2(ctx, js_event_emitter_constructor, "EventEmitter", 0, JS_CFUNC_constructor, 0);

  // Create and set up EventEmitter prototype
  JSValue prototype = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, prototype, "on", JS_NewCFunction(ctx, js_event_emitter_on, "on", 2));
  JS_SetPropertyStr(ctx, prototype, "addListener",
                    JS_NewCFunction(ctx, js_event_emitter_add_listener, "addListener", 2));
  JS_SetPropertyStr(ctx, prototype, "once", JS_NewCFunction(ctx, js_event_emitter_once, "once", 2));
  JS_SetPropertyStr(ctx, prototype, "removeListener",
                    JS_NewCFunction(ctx, js_event_emitter_remove_listener, "removeListener", 2));
  JS_SetPropertyStr(ctx, prototype, "emit", JS_NewCFunction(ctx, js_event_emitter_emit, "emit", 1));
  JS_SetPropertyStr(ctx, prototype, "listenerCount",
                    JS_NewCFunction(ctx, js_event_emitter_listener_count, "listenerCount", 1));
  JS_SetPropertyStr(ctx, prototype, "removeAllListeners",
                    JS_NewCFunction(ctx, js_event_emitter_remove_all_listeners, "removeAllListeners", 0));

  // Add the new methods
  JS_SetPropertyStr(ctx, prototype, "prependListener",
                    JS_NewCFunction(ctx, js_event_emitter_prepend_listener, "prependListener", 2));
  JS_SetPropertyStr(ctx, prototype, "prependOnceListener",
                    JS_NewCFunction(ctx, js_event_emitter_prepend_once_listener, "prependOnceListener", 2));
  JS_SetPropertyStr(ctx, prototype, "eventNames", JS_NewCFunction(ctx, js_event_emitter_event_names, "eventNames", 0));
  JS_SetPropertyStr(ctx, prototype, "listeners", JS_NewCFunction(ctx, js_event_emitter_listeners, "listeners", 1));
  JS_SetPropertyStr(ctx, prototype, "rawListeners",
                    JS_NewCFunction(ctx, js_event_emitter_raw_listeners, "rawListeners", 1));
  JS_SetPropertyStr(ctx, prototype, "off", JS_NewCFunction(ctx, js_event_emitter_off, "off", 2));
  JS_SetPropertyStr(ctx, prototype, "setMaxListeners",
                    JS_NewCFunction(ctx, js_event_emitter_set_max_listeners, "setMaxListeners", 1));
  JS_SetPropertyStr(ctx, prototype, "getMaxListeners",
                    JS_NewCFunction(ctx, js_event_emitter_get_max_listeners, "getMaxListeners", 0));

  // Set the prototype on the constructor
  JS_SetPropertyStr(ctx, EventEmitter, "prototype", prototype);

  // IMPORTANT: For CommonJS compatibility, EventEmitter IS the module export
  // Add other exports as properties to EventEmitter function (like Node.js does)

  // Attach EventTarget as property to EventEmitter
  JSValue EventTarget = JS_NewCFunction2(ctx, js_event_target_constructor, "EventTarget", 0, JS_CFUNC_constructor, 0);

  // Create and set up EventTarget prototype
  JSValue et_prototype = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, et_prototype, "addEventListener",
                    JS_NewCFunction(ctx, js_event_target_add_event_listener, "addEventListener", 2));
  JS_SetPropertyStr(ctx, et_prototype, "removeEventListener",
                    JS_NewCFunction(ctx, js_event_target_remove_event_listener, "removeEventListener", 2));
  JS_SetPropertyStr(ctx, et_prototype, "dispatchEvent",
                    JS_NewCFunction(ctx, js_event_target_dispatch_event, "dispatchEvent", 1));

  // Set the prototype on the EventTarget constructor
  JS_SetPropertyStr(ctx, EventTarget, "prototype", et_prototype);
  JS_SetPropertyStr(ctx, EventEmitter, "EventTarget", EventTarget);

  // Attach Event as property to EventEmitter
  JSValue Event = JS_NewCFunction2(ctx, js_event_constructor, "Event", 1, JS_CFUNC_constructor, 0);
  JS_SetPropertyStr(ctx, EventEmitter, "Event", Event);

  // Attach CustomEvent as property to EventEmitter
  JSValue CustomEvent = JS_NewCFunction2(ctx, js_custom_event_constructor, "CustomEvent", 1, JS_CFUNC_constructor, 0);
  JS_SetPropertyStr(ctx, EventEmitter, "CustomEvent", CustomEvent);

  // Add static utility methods as properties to EventEmitter
  JS_SetPropertyStr(ctx, EventEmitter, "getEventListeners",
                    JS_NewCFunction(ctx, js_events_get_event_listeners, "getEventListeners", 2));
  JS_SetPropertyStr(ctx, EventEmitter, "once", JS_NewCFunction(ctx, js_events_once, "once", 2));
  JS_SetPropertyStr(ctx, EventEmitter, "setMaxListeners",
                    JS_NewCFunction(ctx, js_events_set_max_listeners, "setMaxListeners", 1));
  JS_SetPropertyStr(ctx, EventEmitter, "getMaxListeners",
                    JS_NewCFunction(ctx, js_events_get_max_listeners, "getMaxListeners", 1));
  JS_SetPropertyStr(ctx, EventEmitter, "addAbortListener",
                    JS_NewCFunction(ctx, js_events_add_abort_listener, "addAbortListener", 2));

  // Add captureRejections static property (defaults to false)
  JS_SetPropertyStr(ctx, EventEmitter, "captureRejections", JS_NewBool(ctx, 0));

  // Node exposes defaultMaxListeners (=10) on the module/EventEmitter and a global
  // captureRejectionSymbol (Symbol.for('nodejs.rejection')).
  JS_SetPropertyStr(ctx, EventEmitter, "defaultMaxListeners", JS_NewInt32(ctx, 10));
  JS_SetPropertyStr(ctx, EventEmitter, "captureRejectionSymbol",
                    JS_NewSymbol(ctx, "nodejs.rejection", 1));

  // Add static listenerCount(emitter, eventName) method
  JS_SetPropertyStr(ctx, EventEmitter, "listenerCount",
                    JS_NewCFunction(ctx, js_events_listener_count_static, "listenerCount", 2));

  // Add static on(emitter, eventName) async iterator method
  JS_SetPropertyStr(ctx, EventEmitter, "on", JS_NewCFunction(ctx, js_events_on, "on", 2));

  // Add error handling symbols and features
  JSValue error_monitor = js_events_get_error_monitor(ctx, JS_UNDEFINED, 0, NULL);
  JS_SetPropertyStr(ctx, EventEmitter, "errorMonitor", error_monitor);

  // For backward compatibility and destructuring support, add EventEmitter as property
  // We'll handle this more carefully to avoid potential recursion issues
  JS_SetPropertyStr(ctx, EventEmitter, "EventEmitter", JS_DupValue(ctx, EventEmitter));
  JS_SetPropertyStr(ctx, EventEmitter, "default", JS_DupValue(ctx, EventEmitter));

  // ---- Node 22: captureRejectionSymbol + EventEmitterAsyncResource facade ----
  {
    static const char EV_ALIAS_JS[] =
      "(function(EE){\n"
      "  if (typeof EE.captureRejectionSymbol === 'undefined') {\n"
      "    try { EE.captureRejectionSymbol = Symbol.for('nodejs.rejection'); } catch(e){ EE.captureRejectionSymbol = 'nodejs.rejection'; }\n"
      "  }\n"
      "  if (typeof EE.EventEmitterAsyncResource !== 'function') {\n"
      "    function EEAR(opts) {\n"
      "      if (!(this instanceof EEAR)) return new EEAR(opts);\n"
      "      // Base EventEmitter requires `new`; build a real instance then adopt it as our this.\n"
      "      var base = new EE();\n"
      "      var names = Object.getOwnPropertyNames(base);\n"
      "      for (var i = 0; i < names.length; i++) this[names[i]] = base[names[i]];\n"
      "      opts = opts || {}; this.name = opts.name || 'EventEmitterAsyncResource';\n"
      "      this._asyncId = 1; this._triggerAsyncId = 0;\n"
      "      var self = this;\n"
      "      Object.defineProperty(this, 'asyncId', { get: function(){ return self._asyncId; } });\n"
      "      Object.defineProperty(this, 'triggerAsyncId', { get: function(){ return self._triggerAsyncId; } });\n"
      "    }\n"
      "    if (typeof Object.setPrototypeOf === 'function') Object.setPrototypeOf(EEAR.prototype, EE.prototype);\n"
      "    EEAR.prototype.emitDestroy = function () {};\n"
      "    EE.EventEmitterAsyncResource = EEAR;\n"
      "  }\n"
      "  return EE;\n"
      "})";
    JSValue fn = JS_Eval(ctx, EV_ALIAS_JS, strlen(EV_ALIAS_JS) - 1, "<events-alias>", JS_EVAL_TYPE_GLOBAL);
    if (!JS_IsException(fn)) {
      JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, 1, &EventEmitter);
      JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, fn);
  }

  // Return EventEmitter directly (not wrapped in an object)
  return EventEmitter;
}

// Initialize node:events module for ES modules
int js_node_events_init(JSContext* ctx, JSModuleDef* m) {
  JSValue EventEmitter = JSRT_InitNodeEvents(ctx);  // This now returns EventEmitter directly

  // Export EventEmitter (main export)
  JS_SetModuleExport(ctx, m, "EventEmitter", JS_DupValue(ctx, EventEmitter));
  JS_SetModuleExport(ctx, m, "default", JS_DupValue(ctx, EventEmitter));
  {
    JSValue v = JS_GetPropertyStr(ctx, EventEmitter, "captureRejectionSymbol");
    if (!JS_IsUndefined(v)) JS_SetModuleExport(ctx, m, "captureRejectionSymbol", v); else JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, EventEmitter, "EventEmitterAsyncResource");
    if (!JS_IsUndefined(v)) JS_SetModuleExport(ctx, m, "EventEmitterAsyncResource", v); else JS_FreeValue(ctx, v);
  }

  // Export EventTarget (property of EventEmitter)
  JSValue EventTarget = JS_GetPropertyStr(ctx, EventEmitter, "EventTarget");
  JS_SetModuleExport(ctx, m, "EventTarget", JS_DupValue(ctx, EventTarget));
  JS_FreeValue(ctx, EventTarget);

  // Export Event (property of EventEmitter)
  JSValue Event = JS_GetPropertyStr(ctx, EventEmitter, "Event");
  JS_SetModuleExport(ctx, m, "Event", JS_DupValue(ctx, Event));
  JS_FreeValue(ctx, Event);

  // Export CustomEvent (property of EventEmitter)
  JSValue CustomEvent = JS_GetPropertyStr(ctx, EventEmitter, "CustomEvent");
  JS_SetModuleExport(ctx, m, "CustomEvent", JS_DupValue(ctx, CustomEvent));
  JS_FreeValue(ctx, CustomEvent);

  // Export static utility methods (properties of EventEmitter)
  JSValue getEventListeners = JS_GetPropertyStr(ctx, EventEmitter, "getEventListeners");
  JS_SetModuleExport(ctx, m, "getEventListeners", JS_DupValue(ctx, getEventListeners));
  JS_FreeValue(ctx, getEventListeners);

  JSValue once = JS_GetPropertyStr(ctx, EventEmitter, "once");
  JS_SetModuleExport(ctx, m, "once", JS_DupValue(ctx, once));
  JS_FreeValue(ctx, once);

  JSValue setMaxListeners = JS_GetPropertyStr(ctx, EventEmitter, "setMaxListeners");
  JS_SetModuleExport(ctx, m, "setMaxListeners", JS_DupValue(ctx, setMaxListeners));
  JS_FreeValue(ctx, setMaxListeners);

  JSValue getMaxListeners = JS_GetPropertyStr(ctx, EventEmitter, "getMaxListeners");
  JS_SetModuleExport(ctx, m, "getMaxListeners", JS_DupValue(ctx, getMaxListeners));
  JS_FreeValue(ctx, getMaxListeners);

  JSValue addAbortListener = JS_GetPropertyStr(ctx, EventEmitter, "addAbortListener");
  JS_SetModuleExport(ctx, m, "addAbortListener", JS_DupValue(ctx, addAbortListener));
  JS_FreeValue(ctx, addAbortListener);

  // Export captureRejections static property
  JSValue captureRejections = JS_GetPropertyStr(ctx, EventEmitter, "captureRejections");
  JS_SetModuleExport(ctx, m, "captureRejections", JS_DupValue(ctx, captureRejections));
  JS_FreeValue(ctx, captureRejections);

  // Export static listenerCount(emitter, eventName)
  JSValue listenerCount = JS_GetPropertyStr(ctx, EventEmitter, "listenerCount");
  JS_SetModuleExport(ctx, m, "listenerCount", JS_DupValue(ctx, listenerCount));
  JS_FreeValue(ctx, listenerCount);

  // Export static on(emitter, eventName) async iterator
  JSValue on_static = JS_GetPropertyStr(ctx, EventEmitter, "on");
  JS_SetModuleExport(ctx, m, "on", JS_DupValue(ctx, on_static));
  JS_FreeValue(ctx, on_static);

  // Export errorMonitor symbol (property of EventEmitter)
  JSValue errorMonitor = JS_GetPropertyStr(ctx, EventEmitter, "errorMonitor");
  JS_SetModuleExport(ctx, m, "errorMonitor", JS_DupValue(ctx, errorMonitor));
  JS_FreeValue(ctx, errorMonitor);

  JS_FreeValue(ctx, EventEmitter);
  return 0;
}