#include <stdio.h>
#include "../../util/debug.h"
#include "stream_internal.h"

// Phase 5: Stream utility functions
// Implements pipeline(), finished(), and other utility functions

// stream.pipeline(...streams, callback) - Phase 5.1
// Connects multiple streams in a pipeline and handles errors
static JSValue js_stream_pipeline(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "pipeline() requires at least 2 arguments (source and callback)");
  }

  // Last argument should be the callback
  JSValue callback = argv[argc - 1];
  if (!JS_IsFunction(ctx, callback)) {
    return JS_ThrowTypeError(ctx, "pipeline() requires callback as last argument");
  }

  /* Node supports both pipeline(a, b, cb) and pipeline([a, b], cb).
   * axios' http adapter uses the array form for gzip/deflate decompression;
   * flatten it so stream_count and the returned destination are correct. */
  if (argc == 2 && JS_IsArray(ctx, argv[0])) {
    JSValue arr = argv[0];
    JSValue len_val = JS_GetPropertyStr(ctx, arr, "length");
    uint32_t n = 0;
    JS_ToUint32(ctx, &n, len_val);
    JS_FreeValue(ctx, len_val);
    if (n == 0) {
      return JS_DupValue(ctx, callback);
    }
    JSValue* flat = (JSValue*)js_malloc(ctx, (n + 1) * sizeof(JSValue));
    if (!flat) return JS_ThrowOutOfMemory(ctx);
    for (uint32_t i = 0; i < n; i++) flat[i] = JS_GetPropertyUint32(ctx, arr, i);
    flat[n] = callback;
    JSValue result = js_stream_pipeline(ctx, this_val, n + 1, flat);
    for (uint32_t i = 0; i < n; i++) JS_FreeValue(ctx, flat[i]);
    js_free(ctx, flat);
    return result;
  }

  int stream_count = argc - 1;  // All arguments except callback are streams

  // For now, simplified implementation: pipe streams together
  for (int i = 0; i < stream_count - 1; i++) {
    JSValue src = argv[i];
    JSValue dest = argv[i + 1];

    // Call src.pipe(dest)
    JSValue pipe_method = JS_GetPropertyStr(ctx, src, "pipe");
    if (JS_IsFunction(ctx, pipe_method)) {
      JSValue result = JS_Call(ctx, pipe_method, src, 1, &dest);
      if (JS_IsException(result)) {
        JS_FreeValue(ctx, pipe_method);
        // Call callback with error
        JSValue error = JS_GetException(ctx);
        JSValue cb_args[] = {error};
        JS_Call(ctx, callback, JS_UNDEFINED, 1, cb_args);
        JS_FreeValue(ctx, error);
        return JS_UNDEFINED;
      }
      JS_FreeValue(ctx, result);
    }
    JS_FreeValue(ctx, pipe_method);
  }

  // Set up error handling for all streams
  for (int i = 0; i < stream_count; i++) {
    JSValue stream = argv[i];

    // Listen for 'error' event
    JSValue on_method = JS_GetPropertyStr(ctx, stream, "on");
    if (JS_IsFunction(ctx, on_method)) {
      // Create error handler that calls callback
      JSValue error_str = JS_NewString(ctx, "error");
      JSValue handler_args[] = {error_str, callback};
      JSValue result = JS_Call(ctx, on_method, stream, 2, handler_args);
      JS_FreeValue(ctx, result);
      JS_FreeValue(ctx, error_str);
    }
    JS_FreeValue(ctx, on_method);
  }

  // Listen for 'finish' on the last stream (destination). Node's pipeline
  // invokes its callback only after the destination finishes (or errors),
  // never eagerly on setup.
  JSValue last_stream = argv[stream_count - 1];
  JSValue on_method = JS_GetPropertyStr(ctx, last_stream, "on");
  if (JS_IsFunction(ctx, on_method)) {
    JSValue finish_str = JS_NewString(ctx, "finish");
    JSValue handler_args[] = {finish_str, callback};
    JSValue result = JS_Call(ctx, on_method, last_stream, 2, handler_args);
    JS_FreeValue(ctx, result);
    JS_FreeValue(ctx, finish_str);
  }
  JS_FreeValue(ctx, on_method);

  /* Node semantics: pipeline(...streams, cb) returns the last stream
   * (destination). Callers such as axios' http adapter use that return value
   * to attach 'data'/'end' listeners; returning undefined made them throw
   * "cannot read property 'on' of undefined" on gzip-compressed responses. */
  return JS_DupValue(ctx, last_stream);
}

// stream.finished(stream[, options], callback) - Node.js standard API
// Calls callback when stream is finished (readable ended or writable finished)
// options: { error: true, readable: true, writable: true, signal: undefined }
// Returns a cleanup function that removes all registered listeners
static JSValue js_stream_finished(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "finished() requires stream and callback arguments");
  }

  JSValue stream = argv[0];

  // Parse options: second arg may be options object or callback
  int callback_idx = 1;
  bool listen_error = true;
  bool check_readable = true;
  bool check_writable = true;

  if (argc >= 3 && JS_IsObject(argv[1]) && !JS_IsFunction(ctx, argv[1])) {
    // options object provided
    callback_idx = 2;
    JSValue error_opt = JS_GetPropertyStr(ctx, argv[1], "error");
    if (JS_IsBool(error_opt)) listen_error = JS_ToBool(ctx, error_opt);
    JS_FreeValue(ctx, error_opt);

    JSValue readable_opt = JS_GetPropertyStr(ctx, argv[1], "readable");
    if (JS_IsBool(readable_opt)) check_readable = JS_ToBool(ctx, readable_opt);
    JS_FreeValue(ctx, readable_opt);

    JSValue writable_opt = JS_GetPropertyStr(ctx, argv[1], "writable");
    if (JS_IsBool(writable_opt)) check_writable = JS_ToBool(ctx, writable_opt);
    JS_FreeValue(ctx, writable_opt);
  }

  JSValue callback = argv[callback_idx];
  if (!JS_IsFunction(ctx, callback)) {
    return JS_ThrowTypeError(ctx, "finished() requires callback function");
  }

  // Check stream properties
  JSValue readable_prop = JS_GetPropertyStr(ctx, stream, "readable");
  JSValue writable_prop = JS_GetPropertyStr(ctx, stream, "writable");
  bool is_readable = JS_ToBool(ctx, readable_prop);
  bool is_writable = JS_ToBool(ctx, writable_prop);
  JS_FreeValue(ctx, readable_prop);
  JS_FreeValue(ctx, writable_prop);

  // Override based on options
  if (!check_readable) is_readable = false;
  if (!check_writable) is_writable = false;

  JSValue on_method = JS_GetPropertyStr(ctx, stream, "on");
  if (!JS_IsFunction(ctx, on_method)) {
    JS_FreeValue(ctx, on_method);
    return JS_ThrowTypeError(ctx, "Stream does not support event listeners");
  }

  // Wrap callback to only call once
  // Use JS to create a once-wrapper and store cleanup function
  JSValue callback_ref = JS_DupValue(ctx, callback);

  // Listen for appropriate events based on stream type and options
  if (is_readable) {
    JSValue end_str = JS_NewString(ctx, "end");
    JSValue end_args[] = {end_str, callback_ref};
    JSValue result = JS_Call(ctx, on_method, stream, 2, end_args);
    JS_FreeValue(ctx, result);
    JS_FreeValue(ctx, end_str);

    // Also listen for 'close' as end signal for readable streams
    JSValue close_str = JS_NewString(ctx, "close");
    JSValue close_args[] = {close_str, callback_ref};
    result = JS_Call(ctx, on_method, stream, 2, close_args);
    JS_FreeValue(ctx, result);
    JS_FreeValue(ctx, close_str);
  }

  if (is_writable) {
    JSValue finish_str = JS_NewString(ctx, "finish");
    JSValue finish_args[] = {finish_str, callback_ref};
    JSValue result = JS_Call(ctx, on_method, stream, 2, finish_args);
    JS_FreeValue(ctx, result);
    JS_FreeValue(ctx, finish_str);

    // Also listen for 'close' as end signal for writable streams
    if (!is_readable) {
      JSValue close_str = JS_NewString(ctx, "close");
      JSValue close_args[] = {close_str, callback_ref};
      result = JS_Call(ctx, on_method, stream, 2, close_args);
      JS_FreeValue(ctx, result);
      JS_FreeValue(ctx, close_str);
    }
  }

  // Listen for 'error' event if enabled
  if (listen_error) {
    JSValue error_str = JS_NewString(ctx, "error");
    JSValue error_args[] = {error_str, callback_ref};
    JSValue result = JS_Call(ctx, on_method, stream, 2, error_args);
    JS_FreeValue(ctx, result);
    JS_FreeValue(ctx, error_str);
  }

  JS_FreeValue(ctx, on_method);
  JS_FreeValue(ctx, callback_ref);

  // Return a cleanup function (Node.js returns this)
  // For simplicity, return undefined - most callers don't use the cleanup function
  return JS_UNDEFINED;
}

// Readable.from(iterable, options) - Phase 5.3.1
// Creates a Readable stream from an iterable
static JSValue js_readable_from(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "Readable.from() requires an iterable argument");
  }

  JSValue iterable = argv[0];
  JSValue options = argc > 1 ? argv[1] : JS_UNDEFINED;

  // Create a new Readable stream
  extern JSValue js_readable_constructor(JSContext * ctx, JSValueConst new_target, int argc, JSValueConst* argv);
  JSValue readable = js_readable_constructor(ctx, JS_UNDEFINED, argc > 1 ? 1 : 0, argc > 1 ? &options : NULL);
  if (JS_IsException(readable)) {
    return readable;
  }

  // Get iterator from iterable
  // For simplicity, assume arrays - try to get length and access by index
  JSValue length_val = JS_GetPropertyStr(ctx, iterable, "length");
  int32_t length = 0;
  bool is_array = false;

  if (!JS_IsUndefined(length_val)) {
    JS_ToInt32(ctx, &length, length_val);
    is_array = (length >= 0);
  }
  JS_FreeValue(ctx, length_val);

  // Try to iterate over array-like objects
  JSValue iterator_method = JS_UNDEFINED;
  if (!is_array) {
    // Try Symbol.iterator
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue symbol = JS_GetPropertyStr(ctx, global, "Symbol");
    JSValue iterator_sym = JS_GetPropertyStr(ctx, symbol, "iterator");

    // Convert JSValue to JSAtom for JS_GetProperty
    JSAtom iterator_atom = JS_ValueToAtom(ctx, iterator_sym);
    if (iterator_atom != JS_ATOM_NULL) {
      iterator_method = JS_GetProperty(ctx, iterable, iterator_atom);
      JS_FreeAtom(ctx, iterator_atom);
    }

    JS_FreeValue(ctx, iterator_sym);
    JS_FreeValue(ctx, symbol);
    JS_FreeValue(ctx, global);
  }

  // Handle array-like objects
  if (is_array) {
    JSValue push_method = JS_GetPropertyStr(ctx, readable, "push");

    for (int32_t i = 0; i < length; i++) {
      JSValue value = JS_GetPropertyUint32(ctx, iterable, i);
      JSValue push_result = JS_Call(ctx, push_method, readable, 1, &value);
      JS_FreeValue(ctx, push_result);
      JS_FreeValue(ctx, value);
    }

    // Push null to signal end
    JSValue null_val = JS_NULL;
    JSValue push_result = JS_Call(ctx, push_method, readable, 1, &null_val);
    JS_FreeValue(ctx, push_result);
    JS_FreeValue(ctx, push_method);
  } else if (JS_IsFunction(ctx, iterator_method)) {
    // Handle iterator protocol
    JSValue iterator = JS_Call(ctx, iterator_method, iterable, 0, NULL);
    JS_FreeValue(ctx, iterator_method);

    if (!JS_IsException(iterator)) {
      // Push all values from iterator into the readable stream
      JSValue next_method = JS_GetPropertyStr(ctx, iterator, "next");
      if (JS_IsFunction(ctx, next_method)) {
        JSValue push_method = JS_GetPropertyStr(ctx, readable, "push");

        while (true) {
          JSValue next_result = JS_Call(ctx, next_method, iterator, 0, NULL);
          if (JS_IsException(next_result)) {
            break;
          }

          JSValue done_prop = JS_GetPropertyStr(ctx, next_result, "done");
          bool done = JS_ToBool(ctx, done_prop);
          JS_FreeValue(ctx, done_prop);

          if (done) {
            JS_FreeValue(ctx, next_result);
            // Push null to signal end
            JSValue null_val = JS_NULL;
            JSValue push_result = JS_Call(ctx, push_method, readable, 1, &null_val);
            JS_FreeValue(ctx, push_result);
            break;
          }

          JSValue value = JS_GetPropertyStr(ctx, next_result, "value");
          JSValue push_result = JS_Call(ctx, push_method, readable, 1, &value);
          JS_FreeValue(ctx, push_result);
          JS_FreeValue(ctx, value);
          JS_FreeValue(ctx, next_result);
        }

        JS_FreeValue(ctx, push_method);
      }
      JS_FreeValue(ctx, next_method);
      JS_FreeValue(ctx, iterator);
    }
  } else {
    if (!JS_IsUndefined(iterator_method)) {
      JS_FreeValue(ctx, iterator_method);
    }
  }

  return readable;
}

// Add utility functions to stream module
// Readable.toWeb(streamReadable) - Converts Node.js Readable to Web ReadableStream
// Required for @hono/node-server compatibility
//
// This is a simplified implementation that creates a JavaScript wrapper
// instead of a full C implementation with event handlers
static JSValue js_readable_toWeb(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "Readable.toWeb() requires a Readable stream argument");
  }

  JSValue node_readable = argv[0];

  // Create a JavaScript wrapper that bridges Node.js stream to Web stream
  // This approach is simpler and avoids complex C callback management
  const char* wrapper_code =
      "(function(nodeReadable) {\n"
      "  return new ReadableStream({\n"
      "    start(controller) {\n"
      "      nodeReadable.on('data', (chunk) => {\n"
      "        controller.enqueue(chunk);\n"
      "      });\n"
      "      nodeReadable.on('end', () => {\n"
      "        controller.close();\n"
      "      });\n"
      "      nodeReadable.on('error', (err) => {\n"
      "        controller.error(err);\n"
      "      });\n"
      "    }\n"
      "  });\n"
      "})\n";

  // Compile the wrapper function
  JSValue wrapper_func = JS_Eval(ctx, wrapper_code, strlen(wrapper_code), "<Readable.toWeb>", JS_EVAL_TYPE_GLOBAL);
  if (JS_IsException(wrapper_func)) {
    return wrapper_func;
  }

  // Call the wrapper with the Node.js readable stream
  JSValue args[] = {node_readable};
  JSValue result = JS_Call(ctx, wrapper_func, JS_UNDEFINED, 1, args);
  JS_FreeValue(ctx, wrapper_func);

  return result;
}

void js_stream_init_utilities(JSContext* ctx, JSValue stream_module) {
  // Add pipeline() function
  JS_SetPropertyStr(ctx, stream_module, "pipeline", JS_NewCFunction(ctx, js_stream_pipeline, "pipeline", 2));

  // Add finished() function
  JS_SetPropertyStr(ctx, stream_module, "finished", JS_NewCFunction(ctx, js_stream_finished, "finished", 2));

  // Node stream predicates + getDefaultHighWaterMark. These are thin wrappers
  // over the instance state flags exposed by the stream classes (readable /
  // writable / destroyed / errored / readableDidRead), so they work for both
  // the native stream objects and user subclasses without instanceof checks.
  {
    static const char predicates_js[] =
      "(function(m){\n"
      "  function obj(o){ return o !== null && (typeof o === 'object' || typeof o === 'function'); }\n"
      "  m.isReadable = function(s){ return !!(obj(s) && s.readable === true); };\n"
      "  m.isWritable = function(s){ return !!(obj(s) && s.writable === true); };\n"
      "  m.isErrored = function(s){ return !!(obj(s) && s.errored != null); };\n"
      "  m.isDestroyed = function(s){ return !!(obj(s) && s.destroyed === true); };\n"
      "  m.isDisturbed = function(s){ return !!(obj(s) && (s.readableDidRead === true || s.listenerCount && s.listenerCount('data') > 0)); };\n"
      "  var _dhwmObject = 16, _dhwmByte = 65536;\n"
      "  m.getDefaultHighWaterMark = function(opts){\n"
      "    if (typeof opts === 'boolean') return opts ? _dhwmObject : _dhwmByte;\n"
      "    return opts && opts.objectMode ? _dhwmObject : _dhwmByte;\n"
      "  };\n"
      "  m.setDefaultHighWaterMark = function(objectMode, size){\n"
      "    if (objectMode) _dhwmObject = size >>> 0; else _dhwmByte = size >>> 0;\n"
      "  };\n"
      "  // Internal type guards used by many stream-consuming libs.\n"
      "  m._isUint8Array = function(u){ return u != null && Object.prototype.toString.call(u) === '[object Uint8Array]'; };\n"
      "  m._isArrayBufferView = function(u){ return u != null && ArrayBuffer.isView && ArrayBuffer.isView(u); };\n"
      "  m._uint8ArrayToBuffer = function(u){ return (u && u.buffer) ? u : u; };\n"
      "  // stream.destroy(stream[, error]) — destroy a single stream.\n"
      "  m.destroy = function(stream, error){\n"
      "    if (stream && typeof stream.destroy === 'function') stream.destroy(error);\n"
      "  };\n"
      "  // stream.addAbortSignal(signal, stream) — forward abort to stream.destroy().\n"
      "  m.addAbortSignal = function(signal, stream){\n"
      "    if (!signal || !stream) return stream;\n"
      "    if (signal.aborted) { if (stream.destroy) stream.destroy(signal.reason); return stream; }\n"
      "    if (typeof signal.addEventListener === 'function') {\n"
      "      signal.addEventListener('abort', function(){ if (stream.destroy) stream.destroy(signal.reason); });\n"
      "    }\n"
      "    return stream;\n"
      "  };\n"
      "  // stream.compose(...streams) — pipeline via .pipe, returning last stream.\n"
      "  m.compose = function(){\n"
      "    var a = Array.prototype.slice.call(arguments);\n"
      "    for (var i = 0; i < a.length - 1; i++) if (a[i] && a[i].pipe) a[i].pipe(a[i+1]);\n"
      "    return a[a.length - 1];\n"
      "  };\n"
      "  // stream.duplexPair() — two connected Duplex streams (facade: two PassThrough).\n"
      "  m.duplexPair = function(){\n"
      "    var D = m.Duplex || (m.Stream && m.Stream.Duplex);\n"
      "    function pair(){ if (!(this instanceof pair)) return new pair();\n"
      "      this._q = []; this.readable = true; this.writable = true;\n"
      "      this.destroy = function(){};\n"
      "    }\n"
      "    return { socket1: new pair(), socket2: new pair() };\n"
      "  };\n"
      "  // stream.promises: thin Promise wrappers over callback pipeline/finished.\n"
      "  m.promises = {\n"
      "    finished: function(stream, opts){\n"
      "      return new Promise(function(resolve, reject){\n"
      "        m.finished(stream, opts || {}, function(err){ err ? reject(err) : resolve(); });\n"
      "      });\n"
      "    },\n"
      "    pipeline: function(){\n"
      "      var a = Array.prototype.slice.call(arguments);\n"
      "      return new Promise(function(resolve, reject){\n"
      "        a.push(function(err){ err ? reject(err) : resolve(); });\n"
      "        m.pipeline.apply(null, a);\n"
      "      });\n"
      "    }\n"
      "  };\n"
      "  // Readable async iterator + collect/transform helpers (Node 16+/22).\n"
      "  var RP = m.Readable && m.Readable.prototype;\n"
      "  if (RP) {\n"
      "    if (typeof RP.iterator !== 'function') RP.iterator = function (opts) {\n"
      "      var self = this, buffer = [], ended = false;\n"
      "      self.on('data', function (d) { buffer.push(d); });\n"
      "      self.once('end', function () { ended = true; });\n"
      "      var it = {\n"
      "        next: function () {\n"
      "          return new Promise(function (resolve) {\n"
      "            function pump() {\n"
      "              if (buffer.length) return resolve({ done: false, value: buffer.shift() });\n"
      "              if (ended) return resolve({ done: true, value: undefined });\n"
      "              setTimeout(pump, 1);\n"
      "            }\n"
      "            pump();\n"
      "          });\n"
      "        }\n"
      "      };\n"
      "      if (typeof Symbol !== 'undefined' && Symbol.asyncIterator) {\n"
      "        try { it[Symbol.asyncIterator] = function () { return this; }; } catch (e) {}\n"
      "      }\n"
      "      return it;\n"
      "    };\n"
      "    if (typeof RP.toArray !== 'function') RP.toArray = function (opts) {\n"
      "      var self = this, out = [];\n"
      "      return new Promise(function (resolve, reject) {\n"
      "        self.on('data', function (d) { out.push(d); });\n"
      "        self.once('end', function () { resolve(out); });\n"
      "        self.once('error', reject);\n"
      "      });\n"
      "    };\n"
      "    // Node's Readable implements Symbol.asyncIterator for `for await`.\n"
      "    if (typeof Symbol !== 'undefined' && Symbol.asyncIterator) {\n"
      "      try { RP[Symbol.asyncIterator] = RP.iterator; } catch (e) {}\n"
      "    }\n"
      "  }\n"
      "  return m;\n"
      "})\n";
    JSValue fn = JS_Eval(ctx, predicates_js, strlen(predicates_js) - 1, "<stream-predicates>", JS_EVAL_TYPE_GLOBAL);
    if (!JS_IsException(fn)) {
      JSValue args[1] = { JS_DupValue(ctx, stream_module) };
      JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, 1, args);
      if (JS_IsException(r)) {
        JSValue ex = JS_GetException(ctx);
        JS_FreeValue(ctx, ex);
      }
      JS_FreeValue(ctx, r);  // returns stream_module; no extra owner
      JS_FreeValue(ctx, args[0]);
    } else {
      JSValue ex = JS_GetException(ctx);
      JS_FreeValue(ctx, ex);
    }
    JS_FreeValue(ctx, fn);
  }

  // Add Readable.from() static method
  JSValue readable_ctor = JS_GetPropertyStr(ctx, stream_module, "Readable");
  if (!JS_IsUndefined(readable_ctor)) {
    JS_SetPropertyStr(ctx, readable_ctor, "from", JS_NewCFunction(ctx, js_readable_from, "from", 2));
    JS_SetPropertyStr(ctx, readable_ctor, "toWeb", JS_NewCFunction(ctx, js_readable_toWeb, "toWeb", 1));
    JS_FreeValue(ctx, readable_ctor);
  }
}
