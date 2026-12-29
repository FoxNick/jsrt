#include <string.h>
#include <quickjs-libc.h>
#include "../../util/debug.h"
#include "../../util/jsutils.h"
#include "stream_internal.h"

// Readable stream implementation
JSValue js_readable_constructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  JSValue obj = JS_NewObjectClass(ctx, js_readable_class_id);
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
  stream->readable = true;
  stream->writable = false;
  stream->destroyed = false;
  stream->ended = false;
  stream->errored = false;
  stream->error_value = JS_UNDEFINED;
  stream->buffer_capacity = 16;
  stream->buffered_data = malloc(sizeof(JSValue) * stream->buffer_capacity);

  // Initialize Phase 2: Readable state
  stream->flowing = false;  // Start in paused mode
  stream->reading = false;
  stream->ended_emitted = false;
  stream->readable_emitted = false;
  stream->pipe_destinations = NULL;
  stream->pipe_count = 0;
  stream->pipe_capacity = 0;

  // Set opaque BEFORE initializing EventEmitter to ensure object is fully set up
  JS_SetOpaque(obj, stream);

  // Initialize EventEmitter (stored as "_emitter" property, not in struct)
  init_stream_event_emitter(ctx, obj);

  // Set properties
  JS_DefinePropertyValueStr(ctx, obj, "readable", JS_NewBool(ctx, true), JS_PROP_WRITABLE);
  JS_DefinePropertyValueStr(ctx, obj, "destroyed", JS_NewBool(ctx, false), JS_PROP_WRITABLE);

  return obj;
}

// Readable.prototype.unshift(chunk)
// Node semantics: push data back to the front of the read queue. Returns
// undefined. unshift(null) is a no-op (only push(null) ends the stream).
static JSValue js_readable_unshift(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSStreamData* stream = get_readable_stream_data(ctx, this_val);
  if (!stream) {
    return JS_ThrowTypeError(ctx, "Not a readable stream");
  }
  if (argc < 1 || JS_IsNull(argv[0]) || JS_IsUndefined(argv[0])) {
    return JS_UNDEFINED;
  }
  if (stream->buffer_size >= stream->buffer_capacity) {
    size_t new_cap = stream->buffer_capacity > 0 ? stream->buffer_capacity * 2 : 16;
    JSValue* nb = realloc(stream->buffered_data, sizeof(JSValue) * new_cap);
    if (!nb) return JS_ThrowOutOfMemory(ctx);
    stream->buffered_data = nb;
    stream->buffer_capacity = new_cap;
  }
  memmove(&stream->buffered_data[1], &stream->buffered_data[0],
          sizeof(JSValue) * stream->buffer_size);
  stream->buffered_data[0] = JS_DupValue(ctx, argv[0]);
  stream->buffer_size++;
  stream->ended = false;
  JS_SetPropertyStr(ctx, this_val, "readable", JS_NewBool(ctx, true));
  return JS_UNDEFINED;
}

// Readable.prototype.read([size])
static JSValue js_readable_read(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSStreamData* stream = js_stream_get_data(ctx, this_val, js_readable_class_id);
  if (!stream) {
    return JS_ThrowTypeError(ctx, "Not a readable stream");
  }

  // If stream has ended and no data, return null
  if (stream->ended && stream->buffer_size == 0) {
    return JS_NULL;
  }

  // Parse size parameter (optional)
  int32_t size = -1;  // -1 means read all available
  if (argc > 0 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
    if (JS_ToInt32(ctx, &size, argv[0]) < 0) {
      return JS_EXCEPTION;
    }
  }

  // If no data available, return null
  if (stream->buffer_size == 0) {
    // Mark that we're ready to read
    stream->reading = true;

    // If ended, emit 'end' event if not yet emitted
    if (stream->ended && !stream->ended_emitted) {
      stream->ended_emitted = true;
      stream_emit(ctx, this_val, "end", 0, NULL);
      stream_end_pipes(ctx, stream);
    }

    return JS_NULL;
  }

  // For simplicity, read one chunk at a time (size parameter support can be enhanced later)
  JSValue data = stream->buffered_data[0];

  // Shift buffer
  for (size_t i = 1; i < stream->buffer_size; i++) {
    stream->buffered_data[i - 1] = stream->buffered_data[i];
  }
  stream->buffer_size--;

  // Reset readable_emitted flag so 'readable' can be emitted again
  stream->readable_emitted = false;

  // If buffer is now below highWaterMark, trigger _read()
  // (For now, we don't have _read() callback, but this is where it would be called)

  // If ended and buffer is empty, emit 'end'
  if (stream->ended && stream->buffer_size == 0 && !stream->ended_emitted) {
    stream->ended_emitted = true;
    stream_emit(ctx, this_val, "end", 0, NULL);
    stream_end_pipes(ctx, stream);
  }

  return data;
}

// Readable.prototype.push(chunk, [encoding])
JSValue js_readable_push(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSStreamData* stream = get_readable_stream_data(ctx, this_val);
  if (!stream) {
    return JS_ThrowTypeError(ctx, "Not a readable stream");
  }

  if (argc < 1) {
    return JS_NewBool(ctx, false);
  }

  JSValue chunk = argv[0];

  // If push(null), end the stream
  if (JS_IsNull(chunk)) {
    stream->ended = true;
    JS_SetPropertyStr(ctx, this_val, "readable", JS_NewBool(ctx, false));

    // Emit 'end' event if not already emitted and buffer is empty
    if (!stream->ended_emitted && stream->buffer_size == 0) {
      stream->ended_emitted = true;
      stream_emit(ctx, this_val, "end", 0, NULL);
      // End all pipe destinations (pipe end forwarding)
      stream_end_pipes(ctx, stream);
    }

    return JS_NewBool(ctx, false);
  }

  // Add to buffer
  if (stream->buffer_size >= stream->buffer_capacity) {
    stream->buffer_capacity *= 2;
    stream->buffered_data = realloc(stream->buffered_data, sizeof(JSValue) * stream->buffer_capacity);
  }

  // Apply encoding if set (convert binary chunk to string via unified extractor)
  JSValue processed_chunk = JS_DupValue(ctx, chunk);
  if (stream->options.encoding && strlen(stream->options.encoding) > 0) {
    jsrt_str_t chunk_view;
    if (!JS_IsException(jsrt_typed_array_data(ctx, chunk, &chunk_view))) {
      processed_chunk = JS_NewStringLen(ctx, (const char*)chunk_view.start, chunk_view.length);
    }
    // Non-binary chunks keep their original value.
  }

  stream->buffered_data[stream->buffer_size++] = processed_chunk;

  // If in flowing mode, emit 'data' event immediately
  if (stream->flowing) {
    // Emit data for all buffered chunks
    while (stream->buffer_size > 0 && stream->flowing) {
      JSValue data = stream->buffered_data[0];

      // Shift buffer
      for (size_t i = 1; i < stream->buffer_size; i++) {
        stream->buffered_data[i - 1] = stream->buffered_data[i];
      }
      stream->buffer_size--;

      // Write to all piped destinations
      if (stream->pipe_destinations != NULL && stream->pipe_count > 0) {
        for (size_t i = 0; i < stream->pipe_count; i++) {
          JSValue dest = stream->pipe_destinations[i];
          JSValue write_method = JS_GetPropertyStr(ctx, dest, "write");
          if (JS_IsFunction(ctx, write_method)) {
            JSValue result = JS_Call(ctx, write_method, dest, 1, &data);
            if (!JS_IsException(result)) {
              JS_FreeValue(ctx, result);
            }
          }
          JS_FreeValue(ctx, write_method);
        }
      }

      // Emit 'data' event (stream_emit will dup the value for listeners)
      stream_emit(ctx, this_val, "data", 1, &data);

      // Free the data value after emitting (we own it from the shift)
      JS_FreeValue(ctx, data);
    }

    // If ended and buffer is empty, emit 'end'
    if (stream->ended && stream->buffer_size == 0 && !stream->ended_emitted) {
      stream->ended_emitted = true;
      stream_emit(ctx, this_val, "end", 0, NULL);
      stream_end_pipes(ctx, stream);
    }
  } else {
    // In paused mode, emit 'readable' event if not already emitted
    if (!stream->readable_emitted && stream->buffer_size > 0) {
      stream->readable_emitted = true;
      stream_emit(ctx, this_val, "readable", 0, NULL);
    }
  }

  // Return true if buffer is below highWaterMark, false otherwise (backpressure)
  // For object mode, compare count; for byte mode, we'd need to calculate size
  int highWaterMark = stream->options.highWaterMark;
  bool backpressure = (stream->buffer_size >= (size_t)highWaterMark);

  // Note: For fs.createReadStream, _read() loops internally until EOF or backpressure.
  // For other streams, the _read() method is responsible for scheduling the next read.

  return JS_NewBool(ctx, !backpressure);
}

// Helper to get stream data from any readable stream type
JSStreamData* get_readable_stream_data(JSContext* ctx, JSValueConst this_val) {
  JSStreamData* stream = js_stream_get_data(ctx, this_val, js_readable_class_id);
  if (!stream)
    stream = js_stream_get_data(ctx, this_val, js_duplex_class_id);
  if (!stream)
    stream = js_stream_get_data(ctx, this_val, js_transform_class_id);
  if (!stream)
    stream = js_stream_get_data(ctx, this_val, js_passthrough_class_id);
  return stream;
}

// Readable.prototype.pause()
JSValue js_readable_pause(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSStreamData* stream = get_readable_stream_data(ctx, this_val);
  if (!stream) {
    return JS_ThrowTypeError(ctx, "Not a readable stream");
  }

  if (stream->flowing) {
    stream->flowing = false;
    stream_emit(ctx, this_val, "pause", 0, NULL);
  }

  /* An explicit pause() overrides the deferred resume that on('data')
   * scheduled: the stream must stay paused. */
  JS_SetPropertyStr(ctx, this_val, JSRT_STREAM_RESUME_PENDING_PROP, JS_FALSE);

  return JS_DupValue(ctx, this_val);  // Return this for chaining
}

// Readable.prototype.resume()
JSValue js_readable_resume(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSStreamData* stream = get_readable_stream_data(ctx, this_val);
  if (!stream) {
    return JS_ThrowTypeError(ctx, "Not a readable stream");
  }

  bool was_flowing = stream->flowing;

  if (!stream->flowing) {
    stream->flowing = true;
    stream_emit(ctx, this_val, "resume", 0, NULL);

    // Emit queued data in flowing mode
    while (stream->buffer_size > 0 && stream->flowing) {
      JSValue data = stream->buffered_data[0];

      // Shift buffer
      for (size_t i = 1; i < stream->buffer_size; i++) {
        stream->buffered_data[i - 1] = stream->buffered_data[i];
      }
      stream->buffer_size--;

      // Write to all piped destinations
      if (stream->pipe_destinations != NULL && stream->pipe_count > 0) {
        for (size_t i = 0; i < stream->pipe_count; i++) {
          JSValue dest = stream->pipe_destinations[i];
          JSValue write_method = JS_GetPropertyStr(ctx, dest, "write");
          if (JS_IsFunction(ctx, write_method)) {
            JSValue result = JS_Call(ctx, write_method, dest, 1, &data);
            if (!JS_IsException(result)) {
              JS_FreeValue(ctx, result);
            }
          }
          JS_FreeValue(ctx, write_method);
        }
      }

      // Emit 'data' event
      stream_emit(ctx, this_val, "data", 1, &data);

      // Free the data value after emitting
      JS_FreeValue(ctx, data);
    }

    // If ended and buffer is empty, emit 'end'
    if (stream->ended && stream->buffer_size == 0 && !stream->ended_emitted) {
      stream->ended_emitted = true;
      stream_emit(ctx, this_val, "end", 0, NULL);
      stream_end_pipes(ctx, stream);
    }
  }

  // Call _read() to fetch more data if not ended and still flowing
  // This runs both on first resume AND when called again via nextTick
  if (!stream->ended && stream->flowing) {
    JSValue _read_method = JS_GetPropertyStr(ctx, this_val, "_read");
    if (JS_IsFunction(ctx, _read_method)) {
      JSValue size_arg = JS_NewInt32(ctx, stream->options.highWaterMark);
      JSValue ret = JS_Call(ctx, _read_method, this_val, 1, &size_arg);
      JS_FreeValue(ctx, ret);
      JS_FreeValue(ctx, size_arg);
    }
    JS_FreeValue(ctx, _read_method);
  }

  return JS_DupValue(ctx, this_val);  // Return this for chaining
}

// Readable.prototype.isPaused()
JSValue js_readable_is_paused(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSStreamData* stream = get_readable_stream_data(ctx, this_val);
  if (!stream) {
    return JS_UNDEFINED;
  }

  return JS_NewBool(ctx, !stream->flowing);
}

// Readable.prototype.setEncoding(encoding)
JSValue js_readable_set_encoding(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSStreamData* stream = js_stream_get_data(ctx, this_val, js_readable_class_id);
  if (!stream) {
    return JS_ThrowTypeError(ctx, "Not a readable stream");
  }

  if (argc > 0 && !JS_IsNull(argv[0]) && !JS_IsUndefined(argv[0])) {
    const char* enc = JS_ToCString(ctx, argv[0]);
    if (enc) {
      // Own a copy: JS_ToCString memory dies with argv, and the stream keeps
      // this value for its lifetime (freed in finalizer).
      char* owned = strdup(enc);
      JS_FreeCString(ctx, enc);
      if (owned) {
        free((void*)stream->options.encoding);
        stream->options.encoding = owned;
      }
      // Note: encoding conversion of buffered Buffers to strings is handled
      // by the JS-layer Readable wrapper / StringDecoder.
    }
  }

  return JS_DupValue(ctx, this_val);  // Return this for chaining
}

// Readable.prototype.readable property getter
static JSValue js_readable_get_readable(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSStreamData* stream = js_stream_get_data(ctx, this_val, js_readable_class_id);
  if (!stream) {
    return JS_UNDEFINED;
  }

  return JS_NewBool(ctx, stream->readable && !stream->destroyed);
}

// Readable.prototype.pipe(destination, [options])
JSValue js_readable_pipe(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSStreamData* src = get_readable_stream_data(ctx, this_val);
  if (!src) {
    return JS_ThrowTypeError(ctx, "Not a readable stream");
  }

  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "pipe() requires destination argument");
  }

  JSValue dest = argv[0];

  // Add to pipe destinations
  if (src->pipe_destinations == NULL) {
    src->pipe_capacity = 4;
    src->pipe_destinations = malloc(sizeof(JSValue) * src->pipe_capacity);
  } else if (src->pipe_count >= src->pipe_capacity) {
    src->pipe_capacity *= 2;
    src->pipe_destinations = realloc(src->pipe_destinations, sizeof(JSValue) * src->pipe_capacity);
  }

  src->pipe_destinations[src->pipe_count++] = JS_DupValue(ctx, dest);

  // Emit the 'pipe' event on the SOURCE (the readable), with the
  // destination as the argument. Node emits 'pipe' on the source so the
  // destination can be attached; emitting it on the destination made
  // source.on('pipe') never fire.
  stream_emit(ctx, this_val, "pipe", 1, &dest);

  // Note: End forwarding is handled directly in C when 'end' is emitted
  // (see stream_end_pipes calls in push(null) and resume paths)

  // Start flowing on nextTick so callers (e.g. stream/promises.pipeline)
  // can attach 'end'/'finish' listeners before buffered data and EOF are
  // emitted. Node.js always schedules flowing mode asynchronously.
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue proc = JS_GetPropertyStr(ctx, global, "process");
  JS_FreeValue(ctx, global);
  JSValue next_tick = JS_GetPropertyStr(ctx, proc, "nextTick");
  JS_FreeValue(ctx, proc);
  if (JS_IsFunction(ctx, next_tick)) {
    // Mark the stream so the deferred resume knows it is still wanted;
    // an explicit pause() clears the mark again.
    JS_SetPropertyStr(ctx, this_val, JSRT_STREAM_RESUME_PENDING_PROP, JS_TRUE);
    JSValue resume_fn = JS_NewCFunction(ctx, js_stream_deferred_resume, "resume", 0);
    JSValue stream_ref = JS_DupValue(ctx, this_val);
    JSValue cb_args[2] = {resume_fn, stream_ref};
    JSValue tick_ret = JS_Call(ctx, next_tick, JS_UNDEFINED, 2, cb_args);
    if (JS_IsException(tick_ret))
      js_std_dump_error(ctx);
    JS_FreeValue(ctx, tick_ret);
    // Ownership of cb_args[0] and cb_args[1] transferred to nextTick's queue.
  } else {
    JSValue resume_method = JS_GetPropertyStr(ctx, this_val, "resume");
    if (JS_IsFunction(ctx, resume_method)) {
      JSValue ret = JS_Call(ctx, resume_method, this_val, 0, NULL);
      JS_FreeValue(ctx, ret);
    }
    JS_FreeValue(ctx, resume_method);
  }
  JS_FreeValue(ctx, next_tick);

  return JS_DupValue(ctx, dest);  // Return destination for chaining
}

// Readable.prototype.unpipe([destination])
JSValue js_readable_unpipe(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSStreamData* src = get_readable_stream_data(ctx, this_val);
  if (!src) {
    return JS_ThrowTypeError(ctx, "Not a readable stream");
  }

  if (src->pipe_destinations == NULL || src->pipe_count == 0) {
    return JS_DupValue(ctx, this_val);  // No pipes to remove
  }

  // If no destination specified, unpipe all
  if (argc == 0 || JS_IsUndefined(argv[0])) {
    for (size_t i = 0; i < src->pipe_count; i++) {
      JSValue dest = src->pipe_destinations[i];
      stream_emit(ctx, this_val, "unpipe", 1, &dest);
      JS_FreeValue(ctx, dest);
    }
    src->pipe_count = 0;
  } else {
    // Unpipe specific destination
    JSValue dest_to_remove = argv[0];

    for (size_t i = 0; i < src->pipe_count; i++) {
      // Simple equality check (could be enhanced)
      if (JS_VALUE_GET_PTR(src->pipe_destinations[i]) == JS_VALUE_GET_PTR(dest_to_remove)) {
        JSValue dest = src->pipe_destinations[i];
        stream_emit(ctx, this_val, "unpipe", 1, &dest);
        JS_FreeValue(ctx, dest);

        // Shift remaining destinations
        for (size_t j = i + 1; j < src->pipe_count; j++) {
          src->pipe_destinations[j - 1] = src->pipe_destinations[j];
        }
        src->pipe_count--;
        break;
      }
    }
  }

  return JS_DupValue(ctx, this_val);  // Return this for chaining
}

// Initialize Readable prototype with all methods
void js_readable_init_prototype(JSContext* ctx, JSValue readable_proto) {
  JS_SetPropertyStr(ctx, readable_proto, "read", JS_NewCFunction(ctx, js_readable_read, "read", 1));
  JS_SetPropertyStr(ctx, readable_proto, "push", JS_NewCFunction(ctx, js_readable_push, "push", 2));
  JS_SetPropertyStr(ctx, readable_proto, "unshift", JS_NewCFunction(ctx, js_readable_unshift, "unshift", 1));
  JS_SetPropertyStr(ctx, readable_proto, "pause", JS_NewCFunction(ctx, js_readable_pause, "pause", 0));
  JS_SetPropertyStr(ctx, readable_proto, "resume", JS_NewCFunction(ctx, js_readable_resume, "resume", 0));
  JS_SetPropertyStr(ctx, readable_proto, "isPaused", JS_NewCFunction(ctx, js_readable_is_paused, "isPaused", 0));
  JS_SetPropertyStr(ctx, readable_proto, "setEncoding",
                    JS_NewCFunction(ctx, js_readable_set_encoding, "setEncoding", 1));
  JS_SetPropertyStr(ctx, readable_proto, "pipe", JS_NewCFunction(ctx, js_readable_pipe, "pipe", 2));
  JS_SetPropertyStr(ctx, readable_proto, "unpipe", JS_NewCFunction(ctx, js_readable_unpipe, "unpipe", 1));

  // Add readable property getter
  JSValue get_readable = JS_NewCFunction(ctx, js_readable_get_readable, "get readable", 0);
  JSAtom readable_atom = JS_NewAtom(ctx, "readable");
  JS_DefinePropertyGetSet(ctx, readable_proto, readable_atom, get_readable, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, readable_atom);
}
