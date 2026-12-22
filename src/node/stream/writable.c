#include <string.h>
#include "../../util/debug.h"
#include "stream_internal.h"

// Writable stream implementation
JSValue js_writable_constructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  JSValue obj = JS_NewObjectClass(ctx, js_writable_class_id);
  if (JS_IsException(obj)) {
    return obj;
  }

  JSStreamData* stream = calloc(1, sizeof(JSStreamData));
  if (!stream) {
    JS_FreeValue(ctx, obj);
    return JS_ThrowOutOfMemory(ctx);
  }

  // Parse options (first argument)
  parse_stream_options(ctx, argc > 0 ? argv[0] : JS_UNDEFINED, &stream->options);

  // Initialize base state
  stream->magic = JS_STREAM_MAGIC;  // Set magic number for validation
  stream->readable = false;
  stream->writable = true;
  stream->destroyed = false;
  stream->ended = false;
  stream->errored = false;
  stream->error_value = JS_UNDEFINED;

  // Initialize write buffer
  stream->buffered_data = malloc(sizeof(JSValue) * 16);
  if (!stream->buffered_data) {
    free(stream);
    JS_FreeValue(ctx, obj);
    return JS_ThrowOutOfMemory(ctx);
  }
  stream->buffer_size = 0;
  stream->buffer_capacity = 16;

  // Initialize writable-specific state
  stream->writable_ended = false;
  stream->writable_finished = false;
  stream->writable_corked = 0;
  stream->write_callback_count = 0;
  stream->write_callback_capacity = 0;
  stream->write_callbacks = NULL;
  stream->need_drain = false;

  // Set opaque BEFORE initializing EventEmitter
  JS_SetOpaque(obj, stream);

  // Initialize EventEmitter (stored as "_emitter" property, not in struct)
  init_stream_event_emitter(ctx, obj);

  // Set properties
  JS_DefinePropertyValueStr(ctx, obj, "writable", JS_NewBool(ctx, true), JS_PROP_WRITABLE);
  JS_DefinePropertyValueStr(ctx, obj, "destroyed", JS_NewBool(ctx, false), JS_PROP_WRITABLE);

  // Extract user-provided implementation methods from options and store as
  // internal underscore-prefixed properties. This mirrors Node.js where the
  // `write`/`final`/`destroy` options are bound to the stream instance.
  if (argc > 0 && JS_IsObject(argv[0])) {
    JSValue write_fn = JS_GetPropertyStr(ctx, argv[0], "write");
    if (JS_IsFunction(ctx, write_fn)) {
      JS_SetPropertyStr(ctx, obj, "_write", write_fn);
    } else {
      JS_FreeValue(ctx, write_fn);
    }

    JSValue final_fn = JS_GetPropertyStr(ctx, argv[0], "final");
    if (JS_IsFunction(ctx, final_fn)) {
      JS_SetPropertyStr(ctx, obj, "_final", final_fn);
    } else {
      JS_FreeValue(ctx, final_fn);
    }

    JSValue destroy_fn = JS_GetPropertyStr(ctx, argv[0], "destroy");
    if (JS_IsFunction(ctx, destroy_fn)) {
      JS_SetPropertyStr(ctx, obj, "_destroy", destroy_fn);
    } else {
      JS_FreeValue(ctx, destroy_fn);
    }
  }

  return obj;
}

// No-op callback used when a Writable method is invoked without a user callback
static JSValue js_writable_noop_callback(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)ctx;
  (void)this_val;
  (void)argc;
  (void)argv;
  return JS_UNDEFINED;
}

// Generic Writable initializer - preserves this_val (works with .call(this) pattern)
// Used by follow-redirects and other libraries that call Writable.call(this)
JSValue js_writable_init_generic(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (!JS_IsObject(this_val)) {
    return JS_ThrowTypeError(ctx, "Writable init requires an object as this");
  }

  // Check if already initialized (avoid double-initialization)
  JSValue existing = JS_GetPropertyStr(ctx, this_val, "_emitter");
  if (!JS_IsUndefined(existing)) {
    JS_FreeValue(ctx, existing);
    return JS_DupValue(ctx, this_val);
  }
  JS_FreeValue(ctx, existing);

  // Initialize EventEmitter on this_val
  JSValue emitter = init_stream_event_emitter(ctx, this_val);
  if (JS_IsException(emitter)) {
    return emitter;
  }
  JS_FreeValue(ctx, emitter);

  // Set default writable properties
  JS_SetPropertyStr(ctx, this_val, "writable", JS_NewBool(ctx, true));
  JS_SetPropertyStr(ctx, this_val, "destroyed", JS_NewBool(ctx, false));

  return JS_DupValue(ctx, this_val);
}

// Helper: Calculate buffer size in bytes or object count
static size_t calculate_buffer_size(JSStreamData* stream) {
  if (stream->options.objectMode) {
    return stream->buffer_size;  // In object mode, count objects
  } else {
    // In byte mode, sum up chunk sizes (simplified for now)
    return stream->buffer_size;  // Each chunk counts as 1 unit for now
  }
}

// Helper: Queue a write callback
static int queue_write_callback(JSContext* ctx, JSStreamData* stream, JSValue callback) {
  if (JS_IsUndefined(callback) || JS_IsNull(callback)) {
    return 0;  // No callback to queue
  }

  // Expand callback array if needed
  if (stream->write_callback_count >= stream->write_callback_capacity) {
    size_t new_capacity = stream->write_callback_capacity == 0 ? 4 : stream->write_callback_capacity * 2;
    WriteCallback* new_callbacks = realloc(stream->write_callbacks, sizeof(WriteCallback) * new_capacity);
    if (!new_callbacks) {
      return -1;  // Out of memory
    }
    stream->write_callbacks = new_callbacks;
    stream->write_callback_capacity = new_capacity;
  }

  // Queue the callback
  stream->write_callbacks[stream->write_callback_count].callback = JS_DupValue(ctx, callback);
  stream->write_callback_count++;
  return 0;
}

// Helper: Process all queued callbacks
static void process_write_callbacks(JSContext* ctx, JSStreamData* stream, JSValue error) {
  for (size_t i = 0; i < stream->write_callback_count; i++) {
    JSValue callback = stream->write_callbacks[i].callback;
    if (!JS_IsUndefined(callback)) {
      JSValue args[1];
      int argc = 0;
      if (!JS_IsUndefined(error) && !JS_IsNull(error)) {
        args[0] = error;
        argc = 1;
      }
      JSValue result = JS_Call(ctx, callback, JS_UNDEFINED, argc, argc > 0 ? args : NULL);
      JS_FreeValue(ctx, result);
      JS_FreeValue(ctx, callback);
    }
  }
  stream->write_callback_count = 0;
}

// Writable.prototype.write(chunk, [encoding], [callback])
static JSValue js_writable_write(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSStreamData* stream = get_readable_stream_data(ctx, this_val);
  if (!stream) stream = js_stream_get_data(ctx, this_val, js_writable_class_id);
  if (!stream) {
    return JS_ThrowTypeError(ctx, "Not a writable stream");
  }

  if (argc < 1) {
    return JS_NewBool(ctx, false);
  }

  if (!stream->writable) {
    JSValue err = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, err, "message", JS_NewString(ctx, "write after end"));
    stream_emit(ctx, this_val, "error", 1, &err);
    JS_FreeValue(ctx, err);
    return JS_NewBool(ctx, false);
  }

  if (stream->destroyed) {
    return JS_NewBool(ctx, false);
  }

  // Parse arguments: write(chunk, [encoding], [callback])
  JSValue chunk = argv[0];
  JSValue callback = JS_UNDEFINED;

  // Determine which argument is the callback
  if (argc >= 3) {
    callback = argv[2];
  } else if (argc >= 2 && JS_IsFunction(ctx, argv[1])) {
    callback = argv[1];
  }

  // If corked, just buffer the write
  if (stream->writable_corked > 0) {
    // Expand buffer if needed
    if (stream->buffer_size >= stream->buffer_capacity) {
      size_t new_capacity = stream->buffer_capacity * 2;
      JSValue* new_buffer = realloc(stream->buffered_data, sizeof(JSValue) * new_capacity);
      if (!new_buffer) {
        return JS_ThrowOutOfMemory(ctx);
      }
      stream->buffered_data = new_buffer;
      stream->buffer_capacity = new_capacity;
    }

    stream->buffered_data[stream->buffer_size++] = JS_DupValue(ctx, chunk);

    if (!JS_IsUndefined(callback)) {
      queue_write_callback(ctx, stream, callback);
    }

    return JS_NewBool(ctx, true);
  }

  // Try to invoke the user-provided _write(chunk, encoding, callback) function.
  // This is the core Writable contract: data handed to write() must be forwarded
  // to the underlying sink implemented by the user via _write.
  JSValue write_fn = JS_GetPropertyStr(ctx, this_val, "_write");
  if (JS_IsFunction(ctx, write_fn)) {
    // Determine encoding argument
    JSValue encoding;
    if (argc >= 2 && JS_IsString(argv[1])) {
      encoding = JS_DupValue(ctx, argv[1]);
    } else {
      const char* def_enc = stream->options.defaultEncoding ? stream->options.defaultEncoding : "utf8";
      encoding = JS_NewString(ctx, def_enc);
    }

    // Build the callback passed to _write. If the caller supplied a write
    // callback, forward it directly; otherwise use a no-op so _write still
    // receives a callable third argument (Node.js semantics).
    JSValue cb_arg;
    if (JS_IsFunction(ctx, callback)) {
      cb_arg = JS_DupValue(ctx, callback);
    } else {
      cb_arg = JS_NewCFunction(ctx, js_writable_noop_callback, "callback", 0);
    }

    JSValue write_args[3] = {JS_DupValue(ctx, chunk), encoding, cb_arg};
    JSValue result = JS_Call(ctx, write_fn, this_val, 3, write_args);
    JS_FreeValue(ctx, write_args[0]);
    JS_FreeValue(ctx, write_args[1]);
    JS_FreeValue(ctx, write_args[2]);
    JS_FreeValue(ctx, write_fn);

    if (JS_IsException(result)) {
      return result;
    }
    JS_FreeValue(ctx, result);
  } else {
    JS_FreeValue(ctx, write_fn);

    // No _write implementation: buffer the chunk and invoke the callback
    // immediately. This preserves the previous fallback behaviour for simple
    // Writable usages that only rely on the buffer (e.g. cork/uncork tests).
    if (stream->buffer_size >= stream->buffer_capacity) {
      size_t new_capacity = stream->buffer_capacity * 2;
      JSValue* new_buffer = realloc(stream->buffered_data, sizeof(JSValue) * new_capacity);
      if (!new_buffer) {
        return JS_ThrowOutOfMemory(ctx);
      }
      stream->buffered_data = new_buffer;
      stream->buffer_capacity = new_capacity;
    }
    stream->buffered_data[stream->buffer_size++] = JS_DupValue(ctx, chunk);

    if (!JS_IsUndefined(callback) && !JS_IsNull(callback)) {
      JSValue result = JS_Call(ctx, callback, JS_UNDEFINED, 0, NULL);
      JS_FreeValue(ctx, result);
    }
  }

  // Check if we're over high water mark (backpressure)
  // Return false (backpressure) when buffer exceeds highWaterMark
  size_t current_size = calculate_buffer_size(stream);
  bool backpressure = current_size > (size_t)stream->options.highWaterMark;

  if (backpressure) {
    stream->need_drain = true;
  }

  // Return false if backpressure, true otherwise
  return JS_NewBool(ctx, !backpressure);
}

// Writable.prototype.cork()
static JSValue js_writable_cork(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSStreamData* stream = get_readable_stream_data(ctx, this_val);
  if (!stream) stream = js_stream_get_data(ctx, this_val, js_writable_class_id);
  if (!stream) {
    return JS_ThrowTypeError(ctx, "Not a writable stream");
  }

  stream->writable_corked++;
  return JS_UNDEFINED;
}

// Writable.prototype.uncork()
static JSValue js_writable_uncork(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSStreamData* stream = get_readable_stream_data(ctx, this_val);
  if (!stream) stream = js_stream_get_data(ctx, this_val, js_writable_class_id);
  if (!stream) {
    return JS_ThrowTypeError(ctx, "Not a writable stream");
  }

  if (stream->writable_corked > 0) {
    stream->writable_corked--;

    // If uncorked completely, process buffered writes
    if (stream->writable_corked == 0 && stream->write_callback_count > 0) {
      process_write_callbacks(ctx, stream, JS_UNDEFINED);
    }
  }

  return JS_UNDEFINED;
}

// Writable.prototype.setDefaultEncoding(encoding)
static JSValue js_writable_set_default_encoding(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSStreamData* stream = get_readable_stream_data(ctx, this_val);
  if (!stream) stream = js_stream_get_data(ctx, this_val, js_writable_class_id);
  if (!stream) {
    return JS_ThrowTypeError(ctx, "Not a writable stream");
  }

  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "encoding is required");
  }

  const char* encoding = JS_ToCString(ctx, argv[0]);
  if (!encoding) {
    return JS_EXCEPTION;
  }

  // Validate encoding (basic validation)
  if (strcmp(encoding, "utf8") != 0 && strcmp(encoding, "utf-8") != 0 && strcmp(encoding, "ascii") != 0 &&
      strcmp(encoding, "base64") != 0 && strcmp(encoding, "hex") != 0 && strcmp(encoding, "binary") != 0) {
    JS_FreeCString(ctx, encoding);
    return JS_ThrowTypeError(ctx, "Unknown encoding");
  }

  // Own a copy of the encoding name (JS_ToCString memory is owned by argv[0]
  // and freed below). Free the previous owned copy; encoding/defaultEncoding
  // are independent fields, each individually strdup'd.
  char* owned = strdup(encoding);
  JS_FreeCString(ctx, encoding);
  if (!owned) {
    JS_ThrowOutOfMemory(ctx);
    return JS_EXCEPTION;
  }
  free((void*)stream->options.defaultEncoding);
  stream->options.defaultEncoding = owned;

  return JS_DupValue(ctx, this_val);
}

// Writable.prototype.end([chunk], [encoding], [callback])
// Non-static: shared with Duplex, Transform, PassThrough via stream.c
JSValue js_writable_end(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSStreamData* stream = get_readable_stream_data(ctx, this_val);
  if (!stream) {
    stream = js_stream_get_data(ctx, this_val, js_writable_class_id);
  }
  if (!stream) {
    return JS_ThrowTypeError(ctx, "Not a writable stream");
  }

  if (stream->writable_ended) {
    return JS_UNDEFINED;  // Already ended
  }

  // Parse arguments: end([chunk], [encoding], [callback])
  JSValue callback = JS_UNDEFINED;
  JSValue chunk = JS_UNDEFINED;

  if (argc >= 1) {
    // Check if first arg is a function (callback only)
    if (JS_IsFunction(ctx, argv[0])) {
      callback = argv[0];
    } else {
      chunk = argv[0];
      if (argc >= 2) {
        if (JS_IsFunction(ctx, argv[1])) {
          callback = argv[1];
        } else if (argc >= 3 && JS_IsFunction(ctx, argv[2])) {
          callback = argv[2];
        }
      }
    }
  }

  // If chunk provided, write it first
  if (!JS_IsUndefined(chunk) && !JS_IsNull(chunk)) {
    JSValue write_args[2] = {chunk, callback};
    JSValue write_result = js_writable_write(ctx, this_val, JS_IsUndefined(callback) ? 1 : 2, write_args);
    JS_FreeValue(ctx, write_result);
  } else if (!JS_IsUndefined(callback)) {
    // If only callback provided, register it for finish event
    queue_write_callback(ctx, stream, callback);
  }

  stream->writable = false;
  stream->ended = true;
  stream->writable_ended = true;

  JS_SetPropertyStr(ctx, this_val, "writable", JS_NewBool(ctx, false));

  // Process any pending callbacks
  if (stream->write_callback_count > 0) {
    process_write_callbacks(ctx, stream, JS_UNDEFINED);
  }

  // Invoke the user-provided _flush(callback) if present. This is the Transform
  // contract for emitting trailing transformed data before the readable side
  // ends (e.g. zlib deflate trailer); _final below is the Writable contract.
  JSValue flush_fn = JS_GetPropertyStr(ctx, this_val, "_flush");
  if (JS_IsFunction(ctx, flush_fn)) {
    JSValue flush_cb = JS_NewCFunction(ctx, js_writable_noop_callback, "callback", 0);
    JSValue flush_result = JS_Call(ctx, flush_fn, this_val, 1, &flush_cb);
    JS_FreeValue(ctx, flush_cb);
    if (JS_IsException(flush_result)) {
      JS_FreeValue(ctx, flush_fn);
      JS_FreeValue(ctx, flush_result);
      return JS_EXCEPTION;
    }
    JS_FreeValue(ctx, flush_result);
  }
  JS_FreeValue(ctx, flush_fn);

  // Invoke the user-provided _final(callback) if present. This is the Writable
  // contract for performing any remaining sink work (e.g. flushing trailing
  // bytes) before the stream transitions to the finished state.
  JSValue final_fn = JS_GetPropertyStr(ctx, this_val, "_final");
  if (JS_IsFunction(ctx, final_fn)) {
    JSValue final_cb = JS_NewCFunction(ctx, js_writable_noop_callback, "callback", 0);
    JSValue final_result = JS_Call(ctx, final_fn, this_val, 1, &final_cb);
    JS_FreeValue(ctx, final_cb);
    if (JS_IsException(final_result)) {
      JS_FreeValue(ctx, final_fn);
      JS_FreeValue(ctx, final_result);
      return JS_EXCEPTION;
    }
    JS_FreeValue(ctx, final_result);
  }
  JS_FreeValue(ctx, final_fn);

  // Mark as finished and emit 'finish' event
  stream->writable_finished = true;
  stream_emit(ctx, this_val, "finish", 0, NULL);

  // For Duplex/PassThrough streams, also end the readable side
  // Check if this is also a readable stream (has 'readable' property or is Duplex/Transform/PassThrough)
  JSValue readable_val = JS_GetPropertyStr(ctx, this_val, "readable");
  if (JS_IsBool(readable_val)) {
    // This is a Duplex/PassThrough - push null to end the readable side
    JSValue push_method = JS_GetPropertyStr(ctx, this_val, "push");
    if (JS_IsFunction(ctx, push_method)) {
      JSValue null_val = JS_NULL;
      JSValue ret = JS_Call(ctx, push_method, this_val, 1, &null_val);
      JS_FreeValue(ctx, ret);
    }
    JS_FreeValue(ctx, push_method);
  }
  JS_FreeValue(ctx, readable_val);

  return JS_UNDEFINED;
}

// Property getters

// writable.writable
static JSValue js_writable_get_writable(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSStreamData* stream = get_readable_stream_data(ctx, this_val);
  if (!stream) stream = js_stream_get_data(ctx, this_val, js_writable_class_id);
  if (!stream) return JS_UNDEFINED;
  return JS_NewBool(ctx, stream->writable);
}

// writable.writableEnded
static JSValue js_writable_get_writable_ended(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSStreamData* stream = get_readable_stream_data(ctx, this_val);
  if (!stream) stream = js_stream_get_data(ctx, this_val, js_writable_class_id);
  if (!stream) return JS_UNDEFINED;
  return JS_NewBool(ctx, stream->writable_ended);
}

// writable.writableFinished
static JSValue js_writable_get_writable_finished(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSStreamData* stream = get_readable_stream_data(ctx, this_val);
  if (!stream) stream = js_stream_get_data(ctx, this_val, js_writable_class_id);
  if (!stream) return JS_UNDEFINED;
  return JS_NewBool(ctx, stream->writable_finished);
}

// writable.writableLength
static JSValue js_writable_get_writable_length(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSStreamData* stream = get_readable_stream_data(ctx, this_val);
  if (!stream) stream = js_stream_get_data(ctx, this_val, js_writable_class_id);
  if (!stream) return JS_UNDEFINED;
  return JS_NewInt32(ctx, (int32_t)calculate_buffer_size(stream));
}

// writable.writableHighWaterMark
static JSValue js_writable_get_writable_high_water_mark(JSContext* ctx, JSValueConst this_val, int argc,
                                                        JSValueConst* argv) {
  JSStreamData* stream = get_readable_stream_data(ctx, this_val);
  if (!stream) stream = js_stream_get_data(ctx, this_val, js_writable_class_id);
  if (!stream) return JS_UNDEFINED;
  return JS_NewInt32(ctx, stream->options.highWaterMark);
}

// writable.writableCorked
static JSValue js_writable_get_writable_corked(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSStreamData* stream = get_readable_stream_data(ctx, this_val);
  if (!stream) stream = js_stream_get_data(ctx, this_val, js_writable_class_id);
  if (!stream) return JS_UNDEFINED;
  return JS_NewInt32(ctx, stream->writable_corked);
}

// writable.writableObjectMode
static JSValue js_writable_get_writable_object_mode(JSContext* ctx, JSValueConst this_val, int argc,
                                                    JSValueConst* argv) {
  JSStreamData* stream = get_readable_stream_data(ctx, this_val);
  if (!stream) stream = js_stream_get_data(ctx, this_val, js_writable_class_id);
  if (!stream) return JS_UNDEFINED;
  return JS_NewBool(ctx, stream->options.objectMode);
}

// Initialize Writable prototype with all methods
void js_writable_init_prototype(JSContext* ctx, JSValue writable_proto) {
  // Methods
  JS_SetPropertyStr(ctx, writable_proto, "write", JS_NewCFunction(ctx, js_writable_write, "write", 3));
  JS_SetPropertyStr(ctx, writable_proto, "end", JS_NewCFunction(ctx, js_writable_end, "end", 3));
  JS_SetPropertyStr(ctx, writable_proto, "cork", JS_NewCFunction(ctx, js_writable_cork, "cork", 0));
  JS_SetPropertyStr(ctx, writable_proto, "uncork", JS_NewCFunction(ctx, js_writable_uncork, "uncork", 0));
  JS_SetPropertyStr(ctx, writable_proto, "setDefaultEncoding",
                    JS_NewCFunction(ctx, js_writable_set_default_encoding, "setDefaultEncoding", 1));

  // Property getters
  JSAtom writable_atom = JS_NewAtom(ctx, "writable");
  JS_DefinePropertyGetSet(ctx, writable_proto, writable_atom,
                          JS_NewCFunction(ctx, js_writable_get_writable, "get writable", 0), JS_UNDEFINED,
                          JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, writable_atom);

  JSAtom writable_ended_atom = JS_NewAtom(ctx, "writableEnded");
  JS_DefinePropertyGetSet(ctx, writable_proto, writable_ended_atom,
                          JS_NewCFunction(ctx, js_writable_get_writable_ended, "get writableEnded", 0), JS_UNDEFINED,
                          JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, writable_ended_atom);

  JSAtom writable_finished_atom = JS_NewAtom(ctx, "writableFinished");
  JS_DefinePropertyGetSet(ctx, writable_proto, writable_finished_atom,
                          JS_NewCFunction(ctx, js_writable_get_writable_finished, "get writableFinished", 0),
                          JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, writable_finished_atom);

  JSAtom writable_length_atom = JS_NewAtom(ctx, "writableLength");
  JS_DefinePropertyGetSet(ctx, writable_proto, writable_length_atom,
                          JS_NewCFunction(ctx, js_writable_get_writable_length, "get writableLength", 0), JS_UNDEFINED,
                          JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, writable_length_atom);

  JSAtom writable_hwm_atom = JS_NewAtom(ctx, "writableHighWaterMark");
  JS_DefinePropertyGetSet(
      ctx, writable_proto, writable_hwm_atom,
      JS_NewCFunction(ctx, js_writable_get_writable_high_water_mark, "get writableHighWaterMark", 0), JS_UNDEFINED,
      JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, writable_hwm_atom);

  JSAtom writable_corked_atom = JS_NewAtom(ctx, "writableCorked");
  JS_DefinePropertyGetSet(ctx, writable_proto, writable_corked_atom,
                          JS_NewCFunction(ctx, js_writable_get_writable_corked, "get writableCorked", 0), JS_UNDEFINED,
                          JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, writable_corked_atom);

  JSAtom writable_obj_mode_atom = JS_NewAtom(ctx, "writableObjectMode");
  JS_DefinePropertyGetSet(ctx, writable_proto, writable_obj_mode_atom,
                          JS_NewCFunction(ctx, js_writable_get_writable_object_mode, "get writableObjectMode", 0),
                          JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, writable_obj_mode_atom);
}
