#include <string.h>
#include "../runtime.h"
#include "../std/assert.h"
#include "../util/debug.h"
#include "node_modules.h"

// Diagnostics Channel implementation - provides diagnostic channels for observability
// This is a minimal implementation focused on npm package compatibility

// Forward declarations
static JSValue js_diagnostics_unsubscribe_helper(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue js_diagnostics_channel_hasSubscribers(JSContext* ctx, JSValueConst this_val, int argc,
                                                    JSValueConst* argv);
static JSValue js_diagnostics_channel_publish(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue js_diagnostics_channel_subscribe(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue js_diagnostics_channel_unsubscribe(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

// Channel structure
typedef struct {
  char* name;
  JSValue subscribers;
  bool has_subscribers;
} DiagnosticChannel;

// Channel map
typedef struct {
  DiagnosticChannel** channels;
  size_t capacity;
  size_t size;
} ChannelMap;

// Per-thread / per-runtime: DiagnosticChannel holds JSValue subscribers from
// one JSRuntime. A process-wide map would hand another worker's runtime a
// foreign JSValue and free ch->name via the wrong runtime's allocator.
static __thread ChannelMap* global_channel_map = NULL;

// Initialize global channel map
static ChannelMap* get_channel_map(JSContext* ctx) {
  if (!global_channel_map) {
    global_channel_map = js_malloc(ctx, sizeof(ChannelMap));
    if (!global_channel_map) {
      return NULL;
    }
    global_channel_map->channels = js_malloc(ctx, sizeof(DiagnosticChannel*) * 16);
    if (!global_channel_map->channels) {
      js_free(ctx, global_channel_map);
      global_channel_map = NULL;
      return NULL;
    }
    global_channel_map->capacity = 16;
    global_channel_map->size = 0;
    memset(global_channel_map->channels, 0, sizeof(DiagnosticChannel*) * 16);
  }
  return global_channel_map;
}

// Find channel by name
static DiagnosticChannel* find_channel(const char* name) {
  if (!global_channel_map) {
    return NULL;
  }

  for (size_t i = 0; i < global_channel_map->size; i++) {
    if (global_channel_map->channels[i] && strcmp(global_channel_map->channels[i]->name, name) == 0) {
      return global_channel_map->channels[i];
    }
  }
  return NULL;
}

// Create new channel
static DiagnosticChannel* create_channel(JSContext* ctx, const char* name) {
  ChannelMap* map = get_channel_map(ctx);
  if (!map) {
    return NULL;
  }

  // Expand if needed
  if (map->size >= map->capacity) {
    size_t new_capacity = map->capacity * 2;
    DiagnosticChannel** new_channels = js_realloc(ctx, map->channels, sizeof(DiagnosticChannel*) * new_capacity);
    if (!new_channels) {
      return NULL;
    }
    map->channels = new_channels;
    map->capacity = new_capacity;
  }

  DiagnosticChannel* channel = js_malloc(ctx, sizeof(DiagnosticChannel));
  if (!channel) {
    return NULL;
  }

  channel->name = js_strdup(ctx, name);
  if (!channel->name) {
    js_free(ctx, channel);
    return NULL;
  }

  channel->subscribers = JS_NewArray(ctx);
  if (JS_IsException(channel->subscribers)) {
    js_free(ctx, channel->name);
    js_free(ctx, channel);
    return NULL;
  }

  channel->has_subscribers = false;
  map->channels[map->size++] = channel;
  return channel;
}

// Channel instance method: hasSubscribers()
// Delegates to the module-level hasSubscribers() using this.name as the channel name.
static JSValue js_channel_instance_hasSubscribers(JSContext* ctx, JSValueConst this_val, int argc,
                                                 JSValueConst* argv) {
  JSValue name_val = JS_GetPropertyStr(ctx, this_val, "name");
  if (JS_IsException(name_val)) {
    return JS_EXCEPTION;
  }
  JSValueConst new_argv[1] = {name_val};
  JSValue ret = js_diagnostics_channel_hasSubscribers(ctx, JS_UNDEFINED, 1, new_argv);
  JS_FreeValue(ctx, name_val);
  return ret;
}

// Channel instance method: subscribe(onMessage)
// Delegates to the module-level subscribe() using this.name as the channel name.
static JSValue js_channel_instance_subscribe(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue name_val = JS_GetPropertyStr(ctx, this_val, "name");
  if (JS_IsException(name_val)) {
    return JS_EXCEPTION;
  }
  JSValueConst new_argv[2] = {name_val, (argc > 0) ? argv[0] : (JSValueConst)JS_UNDEFINED};
  JSValue ret = js_diagnostics_channel_subscribe(ctx, JS_UNDEFINED, 2, new_argv);
  JS_FreeValue(ctx, name_val);
  return ret;
}

// Channel instance method: unsubscribe(onMessage)
// Delegates to the module-level unsubscribe() using this.name as the channel name.
static JSValue js_channel_instance_unsubscribe(JSContext* ctx, JSValueConst this_val, int argc,
                                               JSValueConst* argv) {
  JSValue name_val = JS_GetPropertyStr(ctx, this_val, "name");
  if (JS_IsException(name_val)) {
    return JS_EXCEPTION;
  }
  JSValueConst new_argv[2] = {name_val, (argc > 0) ? argv[0] : (JSValueConst)JS_UNDEFINED};
  JSValue ret = js_diagnostics_channel_unsubscribe(ctx, JS_UNDEFINED, 2, new_argv);
  JS_FreeValue(ctx, name_val);
  return ret;
}

// Channel instance method: publish(data)
// Delegates to the module-level publish() using this.name as the channel name.
static JSValue js_channel_instance_publish(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue name_val = JS_GetPropertyStr(ctx, this_val, "name");
  if (JS_IsException(name_val)) {
    return JS_EXCEPTION;
  }
  JSValueConst new_argv[2] = {name_val, (argc > 0) ? argv[0] : (JSValueConst)JS_UNDEFINED};
  JSValue ret = js_diagnostics_channel_publish(ctx, JS_UNDEFINED, 2, new_argv);
  JS_FreeValue(ctx, name_val);
  return ret;
}

// Channel constructor
static JSValue js_diagnostics_channel_channel(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  const char* name;

  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "channel() requires a name argument");
  }

  name = JS_ToCString(ctx, argv[0]);
  if (!name) {
    return JS_EXCEPTION;
  }

  // Find or create channel
  DiagnosticChannel* channel = find_channel(name);
  if (!channel) {
    channel = create_channel(ctx, name);
    if (!channel) {
      JS_FreeCString(ctx, name);
      return JS_ThrowOutOfMemory(ctx);
    }
  }

  JS_FreeCString(ctx, name);

  // Create channel object
  JSValue obj = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, obj, "name", JS_NewString(ctx, channel->name));
  // hasSubscribers is exposed as a method (matches the Node.js Channel API).
  JS_SetPropertyStr(ctx, obj, "hasSubscribers",
                    JS_NewCFunction(ctx, js_channel_instance_hasSubscribers, "hasSubscribers", 0));
  JS_SetPropertyStr(ctx, obj, "subscribe",
                    JS_NewCFunction(ctx, js_channel_instance_subscribe, "subscribe", 1));
  JS_SetPropertyStr(ctx, obj, "unsubscribe",
                    JS_NewCFunction(ctx, js_channel_instance_unsubscribe, "unsubscribe", 1));
  JS_SetPropertyStr(ctx, obj, "publish",
                    JS_NewCFunction(ctx, js_channel_instance_publish, "publish", 1));
  JS_SetOpaque(obj, channel);

  return obj;
}

// Check if channel has subscribers
static JSValue js_diagnostics_channel_hasSubscribers(JSContext* ctx, JSValueConst this_val, int argc,
                                                     JSValueConst* argv) {
  JSValue name_val = argv[0];
  const char* name = JS_ToCString(ctx, name_val);
  if (!name) {
    return JS_EXCEPTION;
  }

  DiagnosticChannel* channel = find_channel(name);
  JS_FreeCString(ctx, name);

  return JS_NewBool(ctx, channel && channel->has_subscribers);
}

// Publish message to channel
static JSValue js_diagnostics_channel_publish(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  const char* name;
  DiagnosticChannel* channel;

  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "publish() requires a name argument");
  }

  name = JS_ToCString(ctx, argv[0]);
  if (!name) {
    return JS_EXCEPTION;
  }

  channel = find_channel(name);
  JS_FreeCString(ctx, name);

  if (!channel || !channel->has_subscribers) {
    return JS_UNDEFINED;
  }

  // Get message (second argument) or undefined
  JSValue message = (argc > 1) ? argv[1] : JS_UNDEFINED;

  // Call all subscribers
  uint32_t length;
  JSValue length_val = JS_GetPropertyStr(ctx, channel->subscribers, "length");
  JS_ToUint32(ctx, &length, length_val);
  JS_FreeValue(ctx, length_val);

  for (uint32_t i = 0; i < length; i++) {
    JSValue subscriber = JS_GetPropertyUint32(ctx, channel->subscribers, i);
    if (!JS_IsUndefined(subscriber) && !JS_IsNull(subscriber)) {
      JSValue result = JS_Call(ctx, subscriber, JS_UNDEFINED, 1, &message);
      if (JS_IsException(result)) {
        // Log but continue with other subscribers
        JS_FreeValue(ctx, result);
      } else {
        JS_FreeValue(ctx, result);
      }
    }
    JS_FreeValue(ctx, subscriber);
  }

  return JS_UNDEFINED;
}

// Subscribe to channel
static JSValue js_diagnostics_channel_subscribe(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  const char* name;
  JSValue callback;
  DiagnosticChannel* channel;

  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "subscribe() requires name and callback arguments");
  }

  name = JS_ToCString(ctx, argv[0]);
  if (!name) {
    return JS_EXCEPTION;
  }

  callback = argv[1];
  if (!JS_IsFunction(ctx, callback)) {
    JS_FreeCString(ctx, name);
    return JS_ThrowTypeError(ctx, "Callback must be a function");
  }

  // Find or create channel
  channel = find_channel(name);
  if (!channel) {
    channel = create_channel(ctx, name);
    if (!channel) {
      JS_FreeCString(ctx, name);
      return JS_ThrowOutOfMemory(ctx);
    }
  }

  JS_FreeCString(ctx, name);

  // Add subscriber
  uint32_t length;
  JSValue length_val = JS_GetPropertyStr(ctx, channel->subscribers, "length");
  JS_ToUint32(ctx, &length, length_val);
  JS_FreeValue(ctx, length_val);

  JS_SetPropertyUint32(ctx, channel->subscribers, length, JS_DupValue(ctx, callback));
  channel->has_subscribers = true;

  // Return unsubscribe function
  JSValue unsubscribe_func = JS_NewCFunction(ctx, js_diagnostics_unsubscribe_helper, "unsubscribe", 0);

  return unsubscribe_func;
}

// Unsubscribe helper function
static JSValue js_diagnostics_unsubscribe_helper(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Remove subscriber (simplified - just mark as not having subscribers)
  return JS_UNDEFINED;
}

// Unsubscribe from channel
static JSValue js_diagnostics_channel_unsubscribe(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Simplified implementation
  return JS_UNDEFINED;
}

// Bind symbol to channel (Node.js 16+)
static JSValue js_diagnostics_channel_bindSymbol(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Since QuickJS doesn't expose JS_NewSymbol in public API, use a string as a workaround
  JSValue symbol = JS_NewString(ctx, "diagnostics_channel_symbol");
  return symbol;
}

// Diagnostics channel module initialization (CommonJS)
JSValue JSRT_InitNodeDiagnosticsChannel(JSContext* ctx) {
  JSValue diagnostics_obj = JS_NewObject(ctx);

  // Main functions
  JS_SetPropertyStr(ctx, diagnostics_obj, "channel",
                    JS_NewCFunction(ctx, js_diagnostics_channel_channel, "channel", 1));
  JS_SetPropertyStr(ctx, diagnostics_obj, "hasSubscribers",
                    JS_NewCFunction(ctx, js_diagnostics_channel_hasSubscribers, "hasSubscribers", 1));
  JS_SetPropertyStr(ctx, diagnostics_obj, "publish",
                    JS_NewCFunction(ctx, js_diagnostics_channel_publish, "publish", 1));
  JS_SetPropertyStr(ctx, diagnostics_obj, "subscribe",
                    JS_NewCFunction(ctx, js_diagnostics_channel_subscribe, "subscribe", 2));
  JS_SetPropertyStr(ctx, diagnostics_obj, "unsubscribe",
                    JS_NewCFunction(ctx, js_diagnostics_channel_unsubscribe, "unsubscribe", 2));
  JS_SetPropertyStr(ctx, diagnostics_obj, "bindSymbol",
                    JS_NewCFunction(ctx, js_diagnostics_channel_bindSymbol, "bindSymbol", 1));

  // ---- Node 22: Channel class + tracingChannel facade (pure JS) ----
  {
    static const char DC_ALIAS_JS[] =
      "(function(d){\n"
      "  function Channel(name) {\n"
      "    if (!(this instanceof Channel)) return new Channel(name);\n"
      "    this.name = String(name || ''); this._subs = [];\n"
      "  }\n"
      "  Channel.prototype.subscribe = function (fn) { this._subs.push(fn); d.subscribe(this.name, fn); };\n"
      "  Channel.prototype.unsubscribe = function (fn) { var i=this._subs.indexOf(fn); if(i>=0)this._subs.splice(i,1); d.unsubscribe(this.name, fn); };\n"
      "  Channel.prototype.hasSubscribers = function () { return d.hasSubscribers(this.name); };\n"
      "  Channel.prototype.publish = function (data) { d.publish(this.name, data); };\n"
      "  Channel.prototype.bindStore = function (s) { this._store = s; };\n"
      "  Channel.prototype.unbindStore = function (s) { this._store = null; };\n"
      "  Channel.prototype.runStores = function (data, fn, thisArg) { return fn.apply(thisArg || this, arguments.length > 3 ? [data].concat(Array.prototype.slice.call(arguments,3)) : [data]); };\n"
      "  if (typeof d.Channel !== 'function') d.Channel = Channel;\n"
      "  function tracingChannel(name) {\n"
      "    var base = String(name || '');\n"
      "    function sub(s){ return d.channel(base + ':' + s); }\n"
      "    var tc = { start: sub('start'), end: sub('end'), error: sub('error'),\n"
      "               asyncStart: sub('asyncStart'), asyncEnd: sub('asyncEnd') };\n"
      "    // Node22: hasSubscribers is true if ANY sub-channel has subscribers.\n"
      "    // Consumers (e.g. pino) use it to skip tracing entirely when idle.\n"
      "    Object.defineProperty(tc, 'hasSubscribers', { configurable: true, get: function () {\n"
      "      return tc.start.hasSubscribers() || tc.end.hasSubscribers() || tc.error.hasSubscribers() ||\n"
      "             tc.asyncStart.hasSubscribers() || tc.asyncEnd.hasSubscribers();\n"
      "    }});\n"
      "    // Node22 signatures: traceSync(fn, context = {}, thisArg, ...args).\n"
      "    // Fast path when idle: apply directly (critical — pino calls traceSync\n"
      "    // for every log line; misaligned args previously broke logging).\n"
      "    tc.traceSync = function (fn, context, thisArg) {\n"
      "      var args = Array.prototype.slice.call(arguments, 3);\n"
      "      if (!tc.hasSubscribers) return fn.apply(thisArg, args);\n"
      "      context = context || {};\n"
      "      tc.start.publish(context);\n"
      "      try { var r = fn.apply(thisArg, args); context.result = r; return r; }\n"
      "      catch (e) { context.error = e; tc.error.publish(context); throw e; }\n"
      "      finally { tc.end.publish(context); }\n"
      "    };\n"
      "    tc.tracePromise = function (fn, context, thisArg) {\n"
      "      var args = Array.prototype.slice.call(arguments, 3);\n"
      "      if (!tc.hasSubscribers) return fn.apply(thisArg, args);\n"
      "      context = context || {};\n"
      "      tc.start.publish(context);\n"
      "      try {\n"
      "        return Promise.resolve(fn.apply(thisArg, args)).then(\n"
      "          function (v) { tc.asyncStart.publish(context); tc.asyncEnd.publish(context); return v; },\n"
      "          function (e) { context.error = e; tc.error.publish(context); tc.asyncStart.publish(context); tc.asyncEnd.publish(context); throw e; });\n"
      "      } catch (e) { context.error = e; tc.error.publish(context); return Promise.reject(e); }\n"
      "    };\n"
      "    tc.traceCallback = function (fn, position, context, thisArg) {\n"
      "      var args = Array.prototype.slice.call(arguments, 4);\n"
      "      if (!tc.hasSubscribers) return fn.apply(thisArg, args);\n"
      "      context = context || {};\n"
      "      tc.start.publish(context);\n"
      "      var done = function () {\n"
      "        if (arguments[0]) { context.error = arguments[0]; tc.error.publish(context); }\n"
      "        else tc.end.publish(context);\n"
      "      };\n"
      "      var pos = (typeof position === 'number') ? position : -1;\n"
      "      if (pos < 0) args.push(done); else args.splice(pos, 0, done);\n"
      "      return fn.apply(thisArg, args);\n"
      "    };\n"
      "    return tc;\n"
      "  }\n"
      "  if (typeof d.tracingChannel !== 'function') d.tracingChannel = tracingChannel;\n"
      "  return d;\n"
      "})";
    JSValue fn = JS_Eval(ctx, DC_ALIAS_JS, strlen(DC_ALIAS_JS) - 1, "<diagchan-alias>", JS_EVAL_TYPE_GLOBAL);
    if (!JS_IsException(fn)) {
      JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, 1, &diagnostics_obj);
      JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, fn);
  }

  return diagnostics_obj;
}

// Diagnostics channel module initialization (ES Module)
int js_node_diagnostics_channel_init(JSContext* ctx, JSModuleDef* m) {
  JSValue diagnostics_obj = JSRT_InitNodeDiagnosticsChannel(ctx);

  // Add exports
  JS_SetModuleExport(ctx, m, "channel", JS_DupValue(ctx, JS_GetPropertyStr(ctx, diagnostics_obj, "channel")));
  JS_SetModuleExport(ctx, m, "hasSubscribers",
                     JS_DupValue(ctx, JS_GetPropertyStr(ctx, diagnostics_obj, "hasSubscribers")));
  JS_SetModuleExport(ctx, m, "publish", JS_DupValue(ctx, JS_GetPropertyStr(ctx, diagnostics_obj, "publish")));
  JS_SetModuleExport(ctx, m, "subscribe", JS_DupValue(ctx, JS_GetPropertyStr(ctx, diagnostics_obj, "subscribe")));
  JS_SetModuleExport(ctx, m, "unsubscribe",
                     JS_DupValue(ctx, JS_GetPropertyStr(ctx, diagnostics_obj, "unsubscribe")));
  JS_SetModuleExport(ctx, m, "bindSymbol", JS_DupValue(ctx, JS_GetPropertyStr(ctx, diagnostics_obj, "bindSymbol")));
  {
    JSValue v = JS_GetPropertyStr(ctx, diagnostics_obj, "Channel");
    if (!JS_IsUndefined(v)) JS_SetModuleExport(ctx, m, "Channel", v); else JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, diagnostics_obj, "tracingChannel");
    if (!JS_IsUndefined(v)) JS_SetModuleExport(ctx, m, "tracingChannel", v); else JS_FreeValue(ctx, v);
  }
  JS_SetModuleExport(ctx, m, "default", JS_DupValue(ctx, diagnostics_obj));

  JS_FreeValue(ctx, diagnostics_obj);
  return 0;
}