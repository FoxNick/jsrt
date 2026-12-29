#include <string.h>
#include <quickjs-libc.h>
#include "../../util/debug.h"
#include "stream_internal.h"

// Helper: Parse options from constructor arguments
void parse_stream_options(JSContext* ctx, JSValueConst options_obj, StreamOptions* opts) {
  // Set defaults
  opts->highWaterMark = 16384;  // 16KB default for byte streams
  opts->objectMode = false;
  opts->encoding = NULL;
  opts->defaultEncoding = NULL;  // NULL means "utf8" (see usage sites); owned via strdup when set
  opts->emitClose = true;
  opts->autoDestroy = true;

  if (JS_IsUndefined(options_obj) || JS_IsNull(options_obj)) {
    return;
  }

  // Parse objectMode first (affects highWaterMark default)
  JSValue obj_mode = JS_GetPropertyStr(ctx, options_obj, "objectMode");
  if (JS_IsBool(obj_mode)) {
    opts->objectMode = JS_ToBool(ctx, obj_mode);
    if (opts->objectMode) {
      opts->highWaterMark = 16;  // Default 16 objects for object mode
    }
  }
  JS_FreeValue(ctx, obj_mode);

  // Parse highWaterMark (overrides objectMode default if explicitly provided)
  JSValue hwm = JS_GetPropertyStr(ctx, options_obj, "highWaterMark");
  if (!JS_IsUndefined(hwm) && !JS_IsNull(hwm)) {
    int32_t value;
    if (JS_ToInt32(ctx, &value, hwm) == 0 && value >= 0) {
      opts->highWaterMark = value;
    }
  }
  JS_FreeValue(ctx, hwm);

  // Parse encoding. JS_ToCString returns memory owned by the JSValue 'enc';
  // it is invalidated by JS_FreeValue. We must strdup to own it for the
  // lifetime of the stream (freed in js_stream_finalizer via free()).
  JSValue enc = JS_GetPropertyStr(ctx, options_obj, "encoding");
  if (!JS_IsUndefined(enc) && !JS_IsNull(enc)) {
    const char* enc_str = JS_ToCString(ctx, enc);
    if (enc_str) {
      char* owned = strdup(enc_str);
      if (owned) opts->encoding = owned;
      JS_FreeCString(ctx, enc_str);
    }
  }
  JS_FreeValue(ctx, enc);

  // Parse defaultEncoding (same ownership rule as encoding).
  JSValue def_enc = JS_GetPropertyStr(ctx, options_obj, "defaultEncoding");
  if (!JS_IsUndefined(def_enc) && !JS_IsNull(def_enc)) {
    const char* def_enc_str = JS_ToCString(ctx, def_enc);
    if (def_enc_str) {
      char* owned = strdup(def_enc_str);
      if (owned) opts->defaultEncoding = owned;
      JS_FreeCString(ctx, def_enc_str);
    }
  }
  JS_FreeValue(ctx, def_enc);

  // Parse emitClose
  JSValue emit_close = JS_GetPropertyStr(ctx, options_obj, "emitClose");
  if (JS_IsBool(emit_close)) {
    opts->emitClose = JS_ToBool(ctx, emit_close);
  }
  JS_FreeValue(ctx, emit_close);

  // Parse autoDestroy
  JSValue auto_destroy = JS_GetPropertyStr(ctx, options_obj, "autoDestroy");
  if (JS_IsBool(auto_destroy)) {
    opts->autoDestroy = JS_ToBool(ctx, auto_destroy);
  }
  JS_FreeValue(ctx, auto_destroy);
}

// Helper: Initialize EventEmitter for a stream
JSValue init_stream_event_emitter(JSContext* ctx, JSValue stream_obj) {
  // Get EventEmitter constructor from global object
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue emitter_ctor = JS_GetPropertyStr(ctx, global, "EventEmitter");

  // If EventEmitter not in global, load it from node:events and register globally
  if (JS_IsUndefined(emitter_ctor) || JS_IsException(emitter_ctor)) {
    JS_FreeValue(ctx, emitter_ctor);

    // Load node:events module
    extern JSValue JSRT_InitNodeEvents(JSContext * ctx);
    JSValue events_module = JSRT_InitNodeEvents(ctx);

    if (!JS_IsException(events_module) && !JS_IsUndefined(events_module)) {
      emitter_ctor = JS_GetPropertyStr(ctx, events_module, "EventEmitter");

      // Register EventEmitter globally for future use
      if (!JS_IsException(emitter_ctor) && !JS_IsUndefined(emitter_ctor)) {
        JS_SetPropertyStr(ctx, global, "EventEmitter", JS_DupValue(ctx, emitter_ctor));
      }

      JS_FreeValue(ctx, events_module);
    }

    if (JS_IsException(emitter_ctor) || JS_IsUndefined(emitter_ctor)) {
      JS_FreeValue(ctx, emitter_ctor);
      JS_FreeValue(ctx, global);
      return JS_UNDEFINED;
    }
  }

  JS_FreeValue(ctx, global);

  // Create EventEmitter instance
  JSValue emitter = JS_CallConstructor(ctx, emitter_ctor, 0, NULL);
  JS_FreeValue(ctx, emitter_ctor);

  if (JS_IsException(emitter)) {
    return JS_UNDEFINED;
  }

  // Store emitter as an internal property
  // JS_SetPropertyStr takes ownership of the value, transferring it to the property
  JS_SetPropertyStr(ctx, stream_obj, "_emitter", emitter);

  // Don't return anything - the emitter is accessed via the _emitter property when needed
  return JS_UNDEFINED;
}

// Helper: Emit an event on stream
// Note: Changed to accept stream_obj instead of stream data to access _emitter property
void stream_emit(JSContext* ctx, JSValueConst stream_obj, const char* event_name, int argc, JSValueConst* argv) {
  JSValue event_emitter = JS_GetPropertyStr(ctx, stream_obj, "_emitter");
  if (JS_IsUndefined(event_emitter) || JS_IsException(event_emitter)) {
    JS_FreeValue(ctx, event_emitter);
    return;
  }

  JSValue emit_method = JS_GetPropertyStr(ctx, event_emitter, "emit");
  if (JS_IsException(emit_method) || JS_IsUndefined(emit_method)) {
    JS_FreeValue(ctx, emit_method);
    JS_FreeValue(ctx, event_emitter);
    return;
  }

  // Build arguments array: [event_name, ...argv]
  JSValue* args = malloc(sizeof(JSValue) * (size_t)(argc + 1));
  if (!args) {
    JS_FreeValue(ctx, emit_method);
    JS_FreeValue(ctx, event_emitter);
    return;
  }
  args[0] = JS_NewString(ctx, event_name);
  for (int i = 0; i < argc; i++) {
    args[i + 1] = JS_DupValue(ctx, argv[i]);
  }

  JSValue result = JS_Call(ctx, emit_method, event_emitter, argc + 1, args);

  // Cleanup
  for (int i = 0; i < argc + 1; i++) {
    JS_FreeValue(ctx, args[i]);
  }
  free(args);
  JS_FreeValue(ctx, emit_method);
  JS_FreeValue(ctx, event_emitter);
  JS_FreeValue(ctx, result);
}

// Helper: End all pipe destinations when source stream ends
// This replaces the JS_Eval approach which had reliability issues
void stream_end_pipes(JSContext* ctx, JSStreamData* stream) {
  if (stream->pipe_destinations == NULL || stream->pipe_count == 0) {
    return;
  }
  for (size_t i = 0; i < stream->pipe_count; i++) {
    JSValue dest = stream->pipe_destinations[i];
    JSValue end_method = JS_GetPropertyStr(ctx, dest, "end");
    if (JS_IsFunction(ctx, end_method)) {
      JSValue ret = JS_Call(ctx, end_method, dest, 0, NULL);
      JS_FreeValue(ctx, ret);
    }
    JS_FreeValue(ctx, end_method);
  }
}

// Helper: ensure _emitter exists on a stream object, auto-initializing if needed
// This handles the Stream.call(this) pattern where the constructor didn't run
static JSValue js_stream_ensure_emitter(JSContext* ctx, JSValueConst this_val) {
  JSValue emitter = JS_GetPropertyStr(ctx, this_val, "_emitter");
  if (!JS_IsUndefined(emitter)) {
    return emitter;  // Already exists, return it (caller owns the ref)
  }
  JS_FreeValue(ctx, emitter);

  // Auto-initialize the EventEmitter on this object
  JSValue init_result = init_stream_event_emitter(ctx, this_val);
  if (JS_IsException(init_result)) {
    return JS_EXCEPTION;
  }
  JS_FreeValue(ctx, init_result);

  // Return the newly created emitter
  return JS_GetPropertyStr(ctx, this_val, "_emitter");
}

// Wrapper methods for EventEmitter on streams
// Deferred resume callback invoked via process.nextTick from js_stream_on.
//
// The resume is skipped when the user paused the stream again after
// registering the 'data' listener: on('data') only asks for flowing mode,
// an explicit pause() must win. Node resumes synchronously there, so a
// pause() that follows is never overridden.
JSValue js_stream_deferred_resume(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)this_val;
  if (argc < 1 || !JS_IsObject(argv[0]))
    return JS_UNDEFINED;

  JSValue pending = JS_GetPropertyStr(ctx, argv[0], JSRT_STREAM_RESUME_PENDING_PROP);
  bool resume_pending = JS_ToBool(ctx, pending);
  JS_FreeValue(ctx, pending);
  if (!resume_pending) {
    return JS_UNDEFINED;
  }
  // Consume the flag: a later explicit resume() must not be blocked.
  JS_SetPropertyStr(ctx, argv[0], JSRT_STREAM_RESUME_PENDING_PROP, JS_FALSE);

  JSValue resume_method = JS_GetPropertyStr(ctx, argv[0], "resume");
  if (JS_IsFunction(ctx, resume_method)) {
    JSValue ret = JS_Call(ctx, resume_method, argv[0], 0, NULL);
    if (JS_IsException(ret))
      js_std_dump_error(ctx);
    JS_FreeValue(ctx, ret);
  }
  JS_FreeValue(ctx, resume_method);
  return JS_UNDEFINED;
}

JSValue js_stream_on(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue emitter = js_stream_ensure_emitter(ctx, this_val);
  if (JS_IsException(emitter) || JS_IsUndefined(emitter)) {
    JS_FreeValue(ctx, emitter);
    return JS_ThrowTypeError(ctx, "Stream has no EventEmitter");
  }

  JSValue on_method = JS_GetPropertyStr(ctx, emitter, "on");
  JSValue result = JS_Call(ctx, on_method, emitter, argc, argv);
  JS_FreeValue(ctx, on_method);
  JS_FreeValue(ctx, emitter);

  // If listening for 'data', auto-resume the stream (Node.js flowing mode).
  // Defer to process.nextTick so listeners registered immediately after on('data')
  // (e.g. on('end')) are in place before buffered data / EOF are emitted.
  if (!JS_IsException(result) && argc >= 1 && JS_IsString(argv[0])) {
    const char* event_name = JS_ToCString(ctx, argv[0]);
    if (event_name && strcmp(event_name, "data") == 0) {
      JS_FreeCString(ctx, event_name);
      JSValue global = JS_GetGlobalObject(ctx);
      JSValue proc = JS_GetPropertyStr(ctx, global, "process");
      JS_FreeValue(ctx, global);
      JSValue next_tick = JS_GetPropertyStr(ctx, proc, "nextTick");
      JS_FreeValue(ctx, proc);
      if (JS_IsFunction(ctx, next_tick)) {
        // Mark the stream so the deferred resume knows it is still wanted;
        // pause() clears the mark again.
        JS_SetPropertyStr(ctx, this_val, JSRT_STREAM_RESUME_PENDING_PROP, JS_TRUE);
        JSValue resume_fn = JS_NewCFunction(ctx, js_stream_deferred_resume, "resume", 0);
        JSValue stream_ref = JS_DupValue(ctx, this_val);
        JSValue cb_args[2] = {resume_fn, stream_ref};
        JSValue tick_ret = JS_Call(ctx, next_tick, JS_UNDEFINED, 2, cb_args);
        if (JS_IsException(tick_ret))
          js_std_dump_error(ctx);
        JS_FreeValue(ctx, tick_ret);
        // Ownership of cb_args[0] and cb_args[1] was transferred to nextTick's queue.
        JS_FreeValue(ctx, next_tick);
      } else {
        JS_FreeValue(ctx, next_tick);
      }
    } else if (event_name) {
      JS_FreeCString(ctx, event_name);
    }
  }

  // Return this for chaining
  if (!JS_IsException(result)) {
    JS_FreeValue(ctx, result);
    return JS_DupValue(ctx, this_val);
  }
  return result;
}

JSValue js_stream_once(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue emitter = js_stream_ensure_emitter(ctx, this_val);
  if (JS_IsException(emitter) || JS_IsUndefined(emitter)) {
    JS_FreeValue(ctx, emitter);
    return JS_ThrowTypeError(ctx, "Stream has no EventEmitter");
  }

  JSValue once_method = JS_GetPropertyStr(ctx, emitter, "once");
  JSValue result = JS_Call(ctx, once_method, emitter, argc, argv);
  JS_FreeValue(ctx, once_method);
  JS_FreeValue(ctx, emitter);

  if (!JS_IsException(result)) {
    JS_FreeValue(ctx, result);
    return JS_DupValue(ctx, this_val);
  }
  return result;
}

JSValue js_stream_emit(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue emitter = js_stream_ensure_emitter(ctx, this_val);
  if (JS_IsException(emitter) || JS_IsUndefined(emitter)) {
    JS_FreeValue(ctx, emitter);
    return JS_ThrowTypeError(ctx, "Stream has no EventEmitter");
  }

  JSValue emit_method = JS_GetPropertyStr(ctx, emitter, "emit");
  JSValue result = JS_Call(ctx, emit_method, emitter, argc, argv);
  JS_FreeValue(ctx, emit_method);
  JS_FreeValue(ctx, emitter);
  return result;
}

JSValue js_stream_off(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue emitter = js_stream_ensure_emitter(ctx, this_val);
  if (JS_IsException(emitter) || JS_IsUndefined(emitter)) {
    JS_FreeValue(ctx, emitter);
    return JS_ThrowTypeError(ctx, "Stream has no EventEmitter");
  }

  JSValue off_method = JS_GetPropertyStr(ctx, emitter, "off");
  JSValue result = JS_Call(ctx, off_method, emitter, argc, argv);
  JS_FreeValue(ctx, off_method);
  JS_FreeValue(ctx, emitter);

  if (!JS_IsException(result)) {
    JS_FreeValue(ctx, result);
    return JS_DupValue(ctx, this_val);
  }
  return result;
}

JSValue js_stream_remove_listener(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue emitter = js_stream_ensure_emitter(ctx, this_val);
  if (JS_IsException(emitter) || JS_IsUndefined(emitter)) {
    JS_FreeValue(ctx, emitter);
    return JS_ThrowTypeError(ctx, "Stream has no EventEmitter");
  }

  JSValue method = JS_GetPropertyStr(ctx, emitter, "removeListener");
  JSValue result = JS_Call(ctx, method, emitter, argc, argv);
  JS_FreeValue(ctx, method);
  JS_FreeValue(ctx, emitter);

  if (!JS_IsException(result)) {
    JS_FreeValue(ctx, result);
    return JS_DupValue(ctx, this_val);
  }
  return result;
}

JSValue js_stream_add_listener(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue emitter = js_stream_ensure_emitter(ctx, this_val);
  if (JS_IsException(emitter) || JS_IsUndefined(emitter)) {
    JS_FreeValue(ctx, emitter);
    return JS_ThrowTypeError(ctx, "Stream has no EventEmitter");
  }

  JSValue method = JS_GetPropertyStr(ctx, emitter, "addListener");
  JSValue result = JS_Call(ctx, method, emitter, argc, argv);
  JS_FreeValue(ctx, method);
  JS_FreeValue(ctx, emitter);

  if (!JS_IsException(result)) {
    JS_FreeValue(ctx, result);
    return JS_DupValue(ctx, this_val);
  }
  return result;
}

JSValue js_stream_remove_all_listeners(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue emitter = js_stream_ensure_emitter(ctx, this_val);
  if (JS_IsException(emitter) || JS_IsUndefined(emitter)) {
    JS_FreeValue(ctx, emitter);
    return JS_ThrowTypeError(ctx, "Stream has no EventEmitter");
  }

  JSValue method = JS_GetPropertyStr(ctx, emitter, "removeAllListeners");
  JSValue result = JS_Call(ctx, method, emitter, argc, argv);
  JS_FreeValue(ctx, method);
  JS_FreeValue(ctx, emitter);

  if (!JS_IsException(result)) {
    JS_FreeValue(ctx, result);
    return JS_DupValue(ctx, this_val);
  }
  return result;
}

JSValue js_stream_listener_count(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue emitter = js_stream_ensure_emitter(ctx, this_val);
  if (JS_IsException(emitter) || JS_IsUndefined(emitter)) {
    JS_FreeValue(ctx, emitter);
    return JS_ThrowTypeError(ctx, "Stream has no EventEmitter");
  }

  JSValue method = JS_GetPropertyStr(ctx, emitter, "listenerCount");
  JSValue result = JS_Call(ctx, method, emitter, argc, argv);
  JS_FreeValue(ctx, method);
  JS_FreeValue(ctx, emitter);
  return result;
}
