#include <string.h>
#include <quickjs-libc.h>
#include "../../util/debug.h"
#include "../../util/jsutils.h"
#include "../stream/stream_internal.h"
#include "zlib_internal.h"

// Zlib stream classes - extends Transform from node:stream
// Provides streaming compression/decompression by wrapping zlib C library

// Zlib stream private data (stored as JS property, not as opaque)
typedef struct {
  ZlibContext* zlib_ctx;
  int format;        // ZLIB_FORMAT_GZIP, ZLIB_FORMAT_DEFLATE, ZLIB_FORMAT_RAW
  bool is_compress;  // true for compression, false for decompression
} ZlibStreamData;

// Helper to get zlib stream data from object
static ZlibStreamData* get_zlib_stream_data(JSContext* ctx, JSValueConst obj) {
  JSValue private_val = JS_GetPropertyStr(ctx, obj, "_zlibData");
  if (JS_IsUndefined(private_val)) {
    JS_FreeValue(ctx, private_val);
    return NULL;
  }

  size_t size;
  uint8_t* buf = JS_GetArrayBuffer(ctx, &size, private_val);
  JS_FreeValue(ctx, private_val);

  if (!buf || size != sizeof(ZlibStreamData)) {
    return NULL;
  }

  return (ZlibStreamData*)buf;
}

// Free function for ArrayBuffer containing ZlibStreamData
static void zlib_stream_data_free(JSRuntime* rt, void* opaque, void* ptr) {
  (void)rt;
  (void)opaque;
  free(ptr);
}

// Helper to set zlib stream data on object
static int set_zlib_stream_data(JSContext* ctx, JSValue obj, ZlibStreamData* data) {
  // Allocate heap memory for the data
  ZlibStreamData* heap_data = malloc(sizeof(ZlibStreamData));
  if (!heap_data) {
    return -1;
  }
  memcpy(heap_data, data, sizeof(ZlibStreamData));

  // Create ArrayBuffer with heap data (will be freed when AB is GC'd)
  JSValue ab = JS_NewArrayBuffer(ctx, (uint8_t*)heap_data, sizeof(ZlibStreamData), zlib_stream_data_free, NULL, 0);
  if (JS_IsException(ab)) {
    free(heap_data);
    return -1;
  }

  int ret = JS_SetPropertyStr(ctx, obj, "_zlibData", ab);
  return ret;
}

// Process data through zlib incrementally
static JSValue zlib_stream_process(JSContext* ctx, ZlibStreamData* zstream, const uint8_t* input, size_t input_len,
                                   bool is_final, uint8_t** output, size_t* output_len) {
  if (!zstream->zlib_ctx) {
    return JS_ThrowInternalError(ctx, "zlib context not initialized");
  }

  ZlibContext* zctx = zstream->zlib_ctx;
  z_stream* strm = &zctx->strm;

  // Set input
  strm->next_in = (Bytef*)input;
  strm->avail_in = input_len;

  // Allocate output buffer (estimate)
  size_t out_capacity = input_len + 1024;  // Extra space for compression overhead
  uint8_t* out_buf = zlib_buffer_acquire(out_capacity, &out_capacity);
  size_t total_out = 0;

  int flush = is_final ? Z_FINISH : Z_NO_FLUSH;

  do {
    // Expand output buffer if needed
    if (total_out >= out_capacity) {
      size_t new_capacity = out_capacity * 2;
      uint8_t* new_buf = zlib_buffer_acquire(new_capacity, &new_capacity);
      memcpy(new_buf, out_buf, total_out);
      zlib_buffer_release(out_buf, out_capacity);
      out_buf = new_buf;
      out_capacity = new_capacity;
    }

    strm->next_out = out_buf + total_out;
    strm->avail_out = out_capacity - total_out;

    int ret = zstream->is_compress ? deflate(strm, flush) : inflate(strm, flush);

    if (ret != Z_OK && ret != Z_STREAM_END && ret != Z_BUF_ERROR) {
      zlib_buffer_release(out_buf, out_capacity);
      return zlib_throw_error(ctx, ret, zstream->is_compress ? "deflate failed" : "inflate failed");
    }

    total_out = out_capacity - strm->avail_out;

    if (ret == Z_STREAM_END) {
      break;
    }
  } while (strm->avail_in > 0 || (is_final && total_out > 0));

  *output = out_buf;
  *output_len = total_out;

  return JS_UNDEFINED;
}

// Create a Buffer chunk (Uint8Array with .length) for the readable side.
// Node's zlib streams emit Buffer chunks; plain ArrayBuffer has no .length
// and breaks downstream consumers (pipe / pipeline / axios).
static JSValue zlib_make_chunk(JSContext* ctx, const uint8_t* data, size_t len) {
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue buf_ctor = JS_GetPropertyStr(ctx, global, "Buffer");
  JSValue chunk = JS_UNDEFINED;
  if (JS_IsFunction(ctx, buf_ctor)) {
    JSValue fn = JS_GetPropertyStr(ctx, buf_ctor, "from");
    if (JS_IsFunction(ctx, fn)) {
      JSValue ab = JS_NewArrayBufferCopy(ctx, data, len);
      chunk = JS_Call(ctx, fn, buf_ctor, 1, &ab);
      JS_FreeValue(ctx, ab);
      if (JS_IsException(chunk)) {
        js_std_dump_error(ctx);
        chunk = JS_UNDEFINED;
      }
    }
    JS_FreeValue(ctx, fn);
  }
  JS_FreeValue(ctx, buf_ctor);
  JS_FreeValue(ctx, global);
  if (JS_IsUndefined(chunk))
    chunk = JS_NewUint8ArrayCopy(ctx, data, len);
  return chunk;
}

// _transform implementation for zlib streams
static JSValue zlib_stream_transform(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 3) {
    return JS_ThrowTypeError(ctx, "_transform requires 3 arguments");
  }

  // Get zlib stream data
  ZlibStreamData* zstream = get_zlib_stream_data(ctx, this_val);
  if (!zstream) {
    return JS_ThrowTypeError(ctx, "Not a zlib stream");
  }

  JSValue chunk = argv[0];
  // JSValue encoding = argv[1];  // Unused
  JSValue callback = argv[2];

  // Get input data (String / TypedArray / DataView / ArrayBuffer). jsrt_to_bytes
  // honours byteOffset for TypedArray/DataView and handles string chunks as utf8,
  // matching Node's zlib stream write() semantics.
  jsrt_bytes_t chunk_data;
  if (jsrt_to_bytes(ctx, &chunk_data, chunk) != 0) {
    JSValue args[] = {JS_NewString(ctx, "Invalid chunk type")};
    JSValue result = JS_Call(ctx, callback, JS_UNDEFINED, 1, args);
    if (JS_IsException(result)) {
      js_std_dump_error(ctx);
    }
    JS_FreeValue(ctx, args[0]);
    return result;
  }
  const uint8_t* input = chunk_data.start;
  size_t input_len = chunk_data.length;

  // Process chunk through zlib
  uint8_t* output;
  size_t output_len;
  JSValue err = zlib_stream_process(ctx, zstream, input, input_len, false, &output, &output_len);

  if (JS_IsException(err)) {
    JSValue args[] = {err};
    JSValue result = JS_Call(ctx, callback, JS_UNDEFINED, 1, args);
    if (JS_IsException(result)) {
      js_std_dump_error(ctx);
    }
    JS_FreeValue(ctx, err);
    jsrt_bytes_free(ctx, &chunk_data);
    return result;
  }

  // Push output to readable side if any
  if (output_len > 0) {
    JSValue output_buf = zlib_make_chunk(ctx, output, output_len);
    zlib_buffer_release(output, output_len);

    JSValue push_fn = JS_GetPropertyStr(ctx, this_val, "push");
    if (JS_IsFunction(ctx, push_fn)) {
      JSValue push_args[] = {output_buf};
      JSValue push_result = JS_Call(ctx, push_fn, this_val, 1, push_args);
      if (JS_IsException(push_result)) {
        js_std_dump_error(ctx);
      }
      JS_FreeValue(ctx, push_result);
    }
    JS_FreeValue(ctx, push_fn);
    JS_FreeValue(ctx, output_buf);
  } else {
    zlib_buffer_release(output, output_len);
  }

  jsrt_bytes_free(ctx, &chunk_data);

  // Call callback to signal completion
  JSValue result = JS_Call(ctx, callback, JS_UNDEFINED, 0, NULL);
  if (JS_IsException(result)) {
    js_std_dump_error(ctx);
  }
  return result;
}

// _flush implementation for zlib streams
static JSValue zlib_stream_flush(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "_flush requires 1 argument");
  }

  ZlibStreamData* zstream = get_zlib_stream_data(ctx, this_val);
  if (!zstream) {
    return JS_ThrowTypeError(ctx, "Not a zlib stream");
  }

  JSValue callback = argv[0];

  // Flush remaining data
  uint8_t* output;
  size_t output_len;
  JSValue err = zlib_stream_process(ctx, zstream, NULL, 0, true, &output, &output_len);

  if (JS_IsException(err)) {
    JSValue args[] = {err};
    JSValue result = JS_Call(ctx, callback, JS_UNDEFINED, 1, args);
    if (JS_IsException(result)) {
      js_std_dump_error(ctx);
    }
    JS_FreeValue(ctx, err);
    return result;
  }

  // Push final output
  if (output_len > 0) {
    JSValue output_buf = zlib_make_chunk(ctx, output, output_len);
    zlib_buffer_release(output, output_len);

    JSValue push_fn = JS_GetPropertyStr(ctx, this_val, "push");
    if (JS_IsFunction(ctx, push_fn)) {
      JSValue push_args[] = {output_buf};
      JSValue push_result = JS_Call(ctx, push_fn, this_val, 1, push_args);
      if (JS_IsException(push_result)) {
        js_std_dump_error(ctx);
      }
      JS_FreeValue(ctx, push_result);
    }
    JS_FreeValue(ctx, push_fn);
    JS_FreeValue(ctx, output_buf);
  } else {
    zlib_buffer_release(output, output_len);
  }

  // Push null to signal end
  JSValue push_fn = JS_GetPropertyStr(ctx, this_val, "push");
  if (JS_IsFunction(ctx, push_fn)) {
    JSValue push_args[] = {JS_NULL};
    JSValue push_result = JS_Call(ctx, push_fn, this_val, 1, push_args);
    if (JS_IsException(push_result)) {
      js_std_dump_error(ctx);
    }
    JS_FreeValue(ctx, push_result);
  }
  JS_FreeValue(ctx, push_fn);

  // Call callback
  JSValue result = JS_Call(ctx, callback, JS_UNDEFINED, 0, NULL);
  return result;
}

// Create a zlib stream base (compression or decompression)
static JSValue create_zlib_stream(JSContext* ctx, int format, bool is_compress, JSValueConst options) {
  // Get Transform constructor - first try from global
  JSValue global_obj = JS_GetGlobalObject(ctx);
  JSValue transform_ctor = JS_GetPropertyStr(ctx, global_obj, "Transform");

  // If not in global, try to require node:stream module
  if (!JS_IsFunction(ctx, transform_ctor)) {
    JS_FreeValue(ctx, transform_ctor);

    // Try to load stream module
    JSValue require_fn = JS_GetPropertyStr(ctx, global_obj, "require");
    if (JS_IsFunction(ctx, require_fn)) {
      JSValue stream_name = JS_NewString(ctx, "node:stream");
      JSValue stream_module = JS_Call(ctx, require_fn, JS_UNDEFINED, 1, &stream_name);
      JS_FreeValue(ctx, stream_name);
      JS_FreeValue(ctx, require_fn);

      if (!JS_IsException(stream_module)) {
        transform_ctor = JS_GetPropertyStr(ctx, stream_module, "Transform");
        JS_FreeValue(ctx, stream_module);
      } else {
        JS_FreeValue(ctx, stream_module);
      }
    } else {
      JS_FreeValue(ctx, require_fn);
    }
  }

  JS_FreeValue(ctx, global_obj);

  if (!JS_IsFunction(ctx, transform_ctor)) {
    JS_FreeValue(ctx, transform_ctor);
    return JS_ThrowReferenceError(ctx, "Transform class not available");
  }

  // Create Transform instance
  // Pass undefined if no options, otherwise dup the options
  JSValue obj;
  if (JS_IsUndefined(options)) {
    obj = JS_CallConstructor(ctx, transform_ctor, 0, NULL);
  } else {
    JSValue opts_arg = JS_DupValue(ctx, options);
    obj = JS_CallConstructor(ctx, transform_ctor, 1, &opts_arg);
    JS_FreeValue(ctx, opts_arg);
  }
  JS_FreeValue(ctx, transform_ctor);

  if (JS_IsException(obj)) {
    return obj;
  }

  // Allocate zlib stream data
  ZlibStreamData zstream_data;
  memset(&zstream_data, 0, sizeof(ZlibStreamData));

  zstream_data.format = format;
  zstream_data.is_compress = is_compress;

  // Parse options
  ZlibOptions opts;
  if (JS_IsUndefined(options) || JS_IsNull(options)) {
    zlib_options_init_defaults(&opts);
  } else if (zlib_parse_options(ctx, options, &opts) < 0) {
    JS_FreeValue(ctx, obj);
    return JS_EXCEPTION;
  }

  // Acquire zlib context
  zstream_data.zlib_ctx = zlib_context_acquire(ctx);
  if (!zstream_data.zlib_ctx) {
    zlib_options_cleanup(&opts);
    JS_FreeValue(ctx, obj);
    return JS_ThrowOutOfMemory(ctx);
  }

  // Initialize zlib context
  int ret;
  if (is_compress) {
    ret = zlib_init_deflate(zstream_data.zlib_ctx, &opts, format);
  } else {
    ret = zlib_init_inflate(zstream_data.zlib_ctx, &opts, format);
  }

  zlib_options_cleanup(&opts);

  if (ret != Z_OK) {
    zlib_context_release(zstream_data.zlib_ctx);
    JS_FreeValue(ctx, obj);
    return zlib_throw_error(ctx, ret, is_compress ? "deflateInit failed" : "inflateInit failed");
  }

  // Store zlib stream data as property
  if (set_zlib_stream_data(ctx, obj, &zstream_data) < 0) {
    zlib_context_release(zstream_data.zlib_ctx);
    JS_FreeValue(ctx, obj);
    return JS_ThrowOutOfMemory(ctx);
  }

  // Override _transform and _flush methods
  JS_SetPropertyStr(ctx, obj, "_transform", JS_NewCFunction(ctx, zlib_stream_transform, "_transform", 3));
  JS_SetPropertyStr(ctx, obj, "_flush", JS_NewCFunction(ctx, zlib_stream_flush, "_flush", 1));

  return obj;
}

// Gzip stream
static JSValue js_create_gzip(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue options = argc > 0 ? argv[0] : JS_UNDEFINED;
  return create_zlib_stream(ctx, ZLIB_FORMAT_GZIP, true, options);
}

// Gunzip stream
static JSValue js_create_gunzip(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue options = argc > 0 ? argv[0] : JS_UNDEFINED;
  return create_zlib_stream(ctx, ZLIB_FORMAT_GZIP, false, options);
}

// Deflate stream
static JSValue js_create_deflate(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue options = argc > 0 ? argv[0] : JS_UNDEFINED;
  return create_zlib_stream(ctx, ZLIB_FORMAT_DEFLATE, true, options);
}

// Inflate stream
static JSValue js_create_inflate(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue options = argc > 0 ? argv[0] : JS_UNDEFINED;
  return create_zlib_stream(ctx, ZLIB_FORMAT_DEFLATE, false, options);
}

// DeflateRaw stream
static JSValue js_create_deflate_raw(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue options = argc > 0 ? argv[0] : JS_UNDEFINED;
  return create_zlib_stream(ctx, ZLIB_FORMAT_RAW, true, options);
}

// InflateRaw stream
static JSValue js_create_inflate_raw(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue options = argc > 0 ? argv[0] : JS_UNDEFINED;
  return create_zlib_stream(ctx, ZLIB_FORMAT_RAW, false, options);
}

// Unzip stream (auto-detect)
static JSValue js_create_unzip(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue options = argc > 0 ? argv[0] : JS_UNDEFINED;

  // For unzip, we need to set windowBits to enable auto-detection
  // Create a modified options object
  JSValue modified_opts = JS_DupValue(ctx, options);
  if (JS_IsUndefined(modified_opts)) {
    modified_opts = JS_NewObject(ctx);
  }

  // Set windowBits to 15 + 32 for auto-detection
  JS_SetPropertyStr(ctx, modified_opts, "windowBits", JS_NewInt32(ctx, 47));  // 15 + 32

  JSValue result = create_zlib_stream(ctx, ZLIB_FORMAT_DEFLATE, false, modified_opts);
  JS_FreeValue(ctx, modified_opts);

  return result;
}

// Initialize zlib stream classes
void zlib_export_streams(JSContext* ctx, JSValue exports) {
  // Export factory functions
  JS_SetPropertyStr(ctx, exports, "createGzip", JS_NewCFunction(ctx, js_create_gzip, "createGzip", 1));
  JS_SetPropertyStr(ctx, exports, "createGunzip", JS_NewCFunction(ctx, js_create_gunzip, "createGunzip", 1));
  JS_SetPropertyStr(ctx, exports, "createDeflate", JS_NewCFunction(ctx, js_create_deflate, "createDeflate", 1));
  JS_SetPropertyStr(ctx, exports, "createInflate", JS_NewCFunction(ctx, js_create_inflate, "createInflate", 1));
  JS_SetPropertyStr(ctx, exports, "createDeflateRaw",
                    JS_NewCFunction(ctx, js_create_deflate_raw, "createDeflateRaw", 1));
  JS_SetPropertyStr(ctx, exports, "createInflateRaw",
                    JS_NewCFunction(ctx, js_create_inflate_raw, "createInflateRaw", 1));
  JS_SetPropertyStr(ctx, exports, "createUnzip", JS_NewCFunction(ctx, js_create_unzip, "createUnzip", 1));
}

// ===========================================================================
// Brotli streaming compression/decompression
// ===========================================================================

// Brotli stream private data (stored as an ArrayBuffer property on the JS object)
typedef struct {
  BrotliEncoderState* encoder;  // non-NULL when compressing
  BrotliDecoderState* decoder;  // non-NULL when decompressing
  bool is_compress;
  BrotliOptions opts;
} BrotliStreamData;

// Helper to get brotli stream data from a JS object
static BrotliStreamData* get_brotli_stream_data(JSContext* ctx, JSValueConst obj) {
  JSValue private_val = JS_GetPropertyStr(ctx, obj, "_brotliData");
  if (JS_IsUndefined(private_val)) {
    JS_FreeValue(ctx, private_val);
    return NULL;
  }

  size_t size;
  uint8_t* buf = JS_GetArrayBuffer(ctx, &size, private_val);
  JS_FreeValue(ctx, private_val);

  if (!buf || size != sizeof(BrotliStreamData)) {
    return NULL;
  }

  return (BrotliStreamData*)buf;
}

// Free function for ArrayBuffer containing BrotliStreamData.
// Destroys the encoder/decoder state before freeing the struct.
static void brotli_stream_data_free(JSRuntime* rt, void* opaque, void* ptr) {
  (void)rt;
  (void)opaque;
  BrotliStreamData* data = (BrotliStreamData*)ptr;
  if (data) {
    if (data->encoder) {
      BrotliEncoderDestroyInstance(data->encoder);
      data->encoder = NULL;
    }
    if (data->decoder) {
      BrotliDecoderDestroyInstance(data->decoder);
      data->decoder = NULL;
    }
    free(data);
  }
}

// Helper to store brotli stream data on a JS object
static int set_brotli_stream_data(JSContext* ctx, JSValue obj, BrotliStreamData* data) {
  BrotliStreamData* heap_data = malloc(sizeof(BrotliStreamData));
  if (!heap_data) {
    return -1;
  }
  memcpy(heap_data, data, sizeof(BrotliStreamData));

  JSValue ab =
      JS_NewArrayBuffer(ctx, (uint8_t*)heap_data, sizeof(BrotliStreamData), brotli_stream_data_free, NULL, 0);
  if (JS_IsException(ab)) {
    free(heap_data);
    return -1;
  }

  int ret = JS_SetPropertyStr(ctx, obj, "_brotliData", ab);
  return ret;
}

// Process data through the Brotli encoder/decoder incrementally.
// On success, writes a heap-allocated output buffer to *output / *output_len
// (caller must free()). On error, throws and returns JS_EXCEPTION.
static JSValue brotli_stream_process(JSContext* ctx, BrotliStreamData* bstream, const uint8_t* input,
                                     size_t input_len, bool is_final, uint8_t** output, size_t* output_len) {
  size_t chunk_size = bstream->opts.chunkSize;
  if (chunk_size == 0) {
    chunk_size = 16 * 1024;
  }

  // Start with a reasonable output buffer and grow as needed.
  size_t out_capacity = input_len + chunk_size;
  if (out_capacity < chunk_size) {
    out_capacity = chunk_size;
  }
  uint8_t* out_buf = (uint8_t*)malloc(out_capacity);
  if (!out_buf) {
    return JS_ThrowOutOfMemory(ctx);
  }

  size_t total_written = 0;

  if (bstream->is_compress) {
    // ---- Compression ----
    BrotliEncoderState* enc = bstream->encoder;
    if (!enc) {
      free(out_buf);
      return JS_ThrowInternalError(ctx, "brotli encoder not initialized");
    }

    const uint8_t* next_in = input;
    size_t available_in = input_len;
    BrotliEncoderOperation op = is_final ? BROTLI_OPERATION_FINISH : BROTLI_OPERATION_PROCESS;

    for (;;) {
      // Grow the output buffer if there is no remaining space.
      if (total_written >= out_capacity) {
        size_t new_capacity = out_capacity * 2;
        uint8_t* new_buf = (uint8_t*)realloc(out_buf, new_capacity);
        if (!new_buf) {
          free(out_buf);
          return JS_ThrowOutOfMemory(ctx);
        }
        out_buf = new_buf;
        out_capacity = new_capacity;
      }

      uint8_t* next_out = out_buf + total_written;
      size_t available_out = out_capacity - total_written;

      BROTLI_BOOL ok = BrotliEncoderCompressStream(enc, op, &available_in, &next_in, &available_out, &next_out, NULL);
      if (ok != BROTLI_TRUE) {
        free(out_buf);
        return JS_ThrowInternalError(ctx, "Brotli compression stream failed");
      }

      total_written = (size_t)(next_out - out_buf);

      // Determine if we are done.
      if (is_final) {
        if (BrotliEncoderIsFinished(enc)) {
          break;
        }
      } else {
        // PROCESS: done when all input consumed and no more buffered output.
        if (available_in == 0 && !BrotliEncoderHasMoreOutput(enc)) {
          break;
        }
      }
    }
  } else {
    // ---- Decompression ----
    BrotliDecoderState* dec = bstream->decoder;
    if (!dec) {
      free(out_buf);
      return JS_ThrowInternalError(ctx, "brotli decoder not initialized");
    }

    const uint8_t* next_in = input;
    size_t available_in = input_len;

    for (;;) {
      // Grow the output buffer if there is no remaining space.
      if (total_written >= out_capacity) {
        size_t new_capacity = out_capacity * 2;
        uint8_t* new_buf = (uint8_t*)realloc(out_buf, new_capacity);
        if (!new_buf) {
          free(out_buf);
          return JS_ThrowOutOfMemory(ctx);
        }
        out_buf = new_buf;
        out_capacity = new_capacity;
      }

      uint8_t* next_out = out_buf + total_written;
      size_t available_out = out_capacity - total_written;

      BrotliDecoderResult result =
          BrotliDecoderDecompressStream(dec, &available_in, &next_in, &available_out, &next_out, NULL);

      total_written = (size_t)(next_out - out_buf);

      if (result == BROTLI_DECODER_RESULT_ERROR) {
        free(out_buf);
        return JS_ThrowInternalError(ctx, "Brotli decompression stream failed");
      }
      // SUCCESS: the brotli stream is fully decoded.
      // NEEDS_MORE_INPUT: consumed all provided input; wait for more chunks.
      if (result == BROTLI_DECODER_RESULT_SUCCESS || result == BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT) {
        break;
      }
      // NEEDS_MORE_OUTPUT: loop again (buffer will grow if necessary).
    }
  }

  *output = out_buf;
  *output_len = total_written;
  return JS_UNDEFINED;
}

// No-op callback (used when manually invoking _transform during end)
static JSValue brotli_noop_callback(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)ctx;
  (void)this_val;
  (void)argc;
  (void)argv;
  return JS_UNDEFINED;
}

// Helper: push raw output bytes to the readable side of a stream.
static void brotli_push_bytes(JSContext* ctx, JSValueConst this_val, const uint8_t* data, size_t len) {
  if (len == 0) {
    return;
  }
  JSValue output_buf = JS_NewArrayBufferCopy(ctx, data, len);
  JSValue push_fn = JS_GetPropertyStr(ctx, this_val, "push");
  if (JS_IsFunction(ctx, push_fn)) {
    JSValue push_args[] = {output_buf};
    JSValue push_result = JS_Call(ctx, push_fn, this_val, 1, push_args);
    if (JS_IsException(push_result)) {
      js_std_dump_error(ctx);
    }
    JS_FreeValue(ctx, push_result);
  }
  JS_FreeValue(ctx, push_fn);
  JS_FreeValue(ctx, output_buf);
}

// _transform implementation for brotli streams
static JSValue brotli_stream_transform(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 3) {
    return JS_ThrowTypeError(ctx, "_transform requires 3 arguments");
  }

  BrotliStreamData* bstream = get_brotli_stream_data(ctx, this_val);
  if (!bstream) {
    return JS_ThrowTypeError(ctx, "Not a brotli stream");
  }

  JSValue chunk = argv[0];
  JSValue callback = argv[2];

  // Get input data (TypedArray / DataView / ArrayBuffer). jsrt_typed_array_data
  // honours byteOffset so subarray chunks compress correctly (the previous
  // JS_GetTypedArrayBuffer(... NULL, NULL, NULL) lookup ignored byteOffset).
  const uint8_t* input = NULL;
  size_t input_len = 0;
  jsrt_str_t chunk_data;
  if (JS_IsException(jsrt_typed_array_data(ctx, chunk, &chunk_data))) {
    JSValue args[] = {JS_NewString(ctx, "Invalid chunk type")};
    JSValue result = JS_Call(ctx, callback, JS_UNDEFINED, 1, args);
    if (JS_IsException(result)) {
      js_std_dump_error(ctx);
    }
    JS_FreeValue(ctx, args[0]);
    return result;
  }
  input = chunk_data.start;
  input_len = chunk_data.length;

  // Process chunk through brotli
  uint8_t* output;
  size_t output_len;
  JSValue err = brotli_stream_process(ctx, bstream, input, input_len, false, &output, &output_len);

  if (JS_IsException(err)) {
    JSValue args[] = {err};
    JSValue result = JS_Call(ctx, callback, JS_UNDEFINED, 1, args);
    if (JS_IsException(result)) {
      js_std_dump_error(ctx);
    }
    JS_FreeValue(ctx, err);
    return result;
  }

  // Push output to readable side if any
  if (output_len > 0) {
    JSValue output_buf = JS_NewArrayBufferCopy(ctx, output, output_len);
    free(output);

    JSValue push_fn = JS_GetPropertyStr(ctx, this_val, "push");
    if (JS_IsFunction(ctx, push_fn)) {
      JSValue push_args[] = {output_buf};
      JSValue push_result = JS_Call(ctx, push_fn, this_val, 1, push_args);
      if (JS_IsException(push_result)) {
        js_std_dump_error(ctx);
      }
      JS_FreeValue(ctx, push_result);
    }
    JS_FreeValue(ctx, push_fn);
    JS_FreeValue(ctx, output_buf);
  } else {
    free(output);
  }

  // Call callback to signal completion
  JSValue result = JS_Call(ctx, callback, JS_UNDEFINED, 0, NULL);
  if (JS_IsException(result)) {
    js_std_dump_error(ctx);
  }
  return result;
}

// _flush implementation for brotli streams
static JSValue brotli_stream_flush(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "_flush requires 1 argument");
  }

  BrotliStreamData* bstream = get_brotli_stream_data(ctx, this_val);
  if (!bstream) {
    return JS_ThrowTypeError(ctx, "Not a brotli stream");
  }

  JSValue callback = argv[0];

  // Flush remaining data (empty input, finalize).
  // For compression this drains the encoder with BROTLI_OPERATION_FINISH.
  // For decompression this is a no-op (decoder has no finish step), but we
  // still call to be consistent.
  uint8_t* output;
  size_t output_len;
  JSValue err = brotli_stream_process(ctx, bstream, NULL, 0, true, &output, &output_len);

  if (JS_IsException(err)) {
    JSValue args[] = {err};
    JSValue result = JS_Call(ctx, callback, JS_UNDEFINED, 1, args);
    if (JS_IsException(result)) {
      js_std_dump_error(ctx);
    }
    JS_FreeValue(ctx, err);
    return result;
  }

  // Push final output
  if (output_len > 0) {
    JSValue output_buf = JS_NewArrayBufferCopy(ctx, output, output_len);
    free(output);

    JSValue push_fn = JS_GetPropertyStr(ctx, this_val, "push");
    if (JS_IsFunction(ctx, push_fn)) {
      JSValue push_args[] = {output_buf};
      JSValue push_result = JS_Call(ctx, push_fn, this_val, 1, push_args);
      if (JS_IsException(push_result)) {
        js_std_dump_error(ctx);
      }
      JS_FreeValue(ctx, push_result);
    }
    JS_FreeValue(ctx, push_fn);
    JS_FreeValue(ctx, output_buf);
  } else {
    free(output);
  }

  // Push null to signal end of stream
  JSValue push_fn = JS_GetPropertyStr(ctx, this_val, "push");
  if (JS_IsFunction(ctx, push_fn)) {
    JSValue push_args[] = {JS_NULL};
    JSValue push_result = JS_Call(ctx, push_fn, this_val, 1, push_args);
    if (JS_IsException(push_result)) {
      js_std_dump_error(ctx);
    }
    JS_FreeValue(ctx, push_result);
  }
  JS_FreeValue(ctx, push_fn);

  // Call callback
  JSValue result = JS_Call(ctx, callback, JS_UNDEFINED, 0, NULL);
  return result;
}

// Custom end() override for brotli streams.
// The JSRT Transform implementation does not call _flush() when the writable
// side ends, so we override end() to finalize the brotli encoder/decoder
// (BROTLI_OPERATION_FINISH for compression) and push any remaining output
// before delegating to the original end() method.
static JSValue brotli_stream_end(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  BrotliStreamData* bstream = get_brotli_stream_data(ctx, this_val);
  if (!bstream) {
    return JS_ThrowTypeError(ctx, "Not a brotli stream");
  }

  // If a chunk argument is provided, process it through _transform first.
  if (argc >= 1 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0]) && !JS_IsFunction(ctx, argv[0])) {
    JSValue transform_fn = JS_GetPropertyStr(ctx, this_val, "_transform");
    if (JS_IsFunction(ctx, transform_fn)) {
      JSValue cb = JS_NewCFunction(ctx, brotli_noop_callback, "callback", 0);
      JSValue enc = JS_NewString(ctx, "buffer");
      JSValue targs[] = {JS_DupValue(ctx, argv[0]), enc, cb};
      JSValue tresult = JS_Call(ctx, transform_fn, this_val, 3, targs);
      if (JS_IsException(tresult)) {
        js_std_dump_error(ctx);
      }
      JS_FreeValue(ctx, tresult);
      JS_FreeValue(ctx, targs[0]);
      JS_FreeValue(ctx, enc);
      JS_FreeValue(ctx, cb);
    }
    JS_FreeValue(ctx, transform_fn);
  }

  // Finalize the brotli stream (BROTLI_OPERATION_FINISH for compression).
  uint8_t* output;
  size_t output_len;
  JSValue err = brotli_stream_process(ctx, bstream, NULL, 0, true, &output, &output_len);
  if (JS_IsException(err)) {
    return err;
  }

  // Push any final output to the readable side.
  brotli_push_bytes(ctx, this_val, output, output_len);
  free(output);

  // Delegate to the original end() method (stored as _origEnd) to set stream
  // state, emit 'finish', and push null to end the readable side.
  JSValue orig_end = JS_GetPropertyStr(ctx, this_val, "_origEnd");
  if (JS_IsFunction(ctx, orig_end)) {
    // Forward a callback if one was provided as the last argument.
    JSValue result;
    if (argc >= 1 && JS_IsFunction(ctx, argv[argc - 1])) {
      result = JS_Call(ctx, orig_end, this_val, 1, &argv[argc - 1]);
    } else {
      result = JS_Call(ctx, orig_end, this_val, 0, NULL);
    }
    JS_FreeValue(ctx, orig_end);
    return result;
  }
  JS_FreeValue(ctx, orig_end);

  return JS_UNDEFINED;
}

// Create a brotli stream (compression or decompression)
static JSValue create_brotli_stream(JSContext* ctx, bool is_compress, JSValueConst options) {
  // Get Transform constructor (same logic as the zlib variant)
  JSValue global_obj = JS_GetGlobalObject(ctx);
  JSValue transform_ctor = JS_GetPropertyStr(ctx, global_obj, "Transform");

  if (!JS_IsFunction(ctx, transform_ctor)) {
    JS_FreeValue(ctx, transform_ctor);

    JSValue require_fn = JS_GetPropertyStr(ctx, global_obj, "require");
    if (JS_IsFunction(ctx, require_fn)) {
      JSValue stream_name = JS_NewString(ctx, "node:stream");
      JSValue stream_module = JS_Call(ctx, require_fn, JS_UNDEFINED, 1, &stream_name);
      JS_FreeValue(ctx, stream_name);
      JS_FreeValue(ctx, require_fn);

      if (!JS_IsException(stream_module)) {
        transform_ctor = JS_GetPropertyStr(ctx, stream_module, "Transform");
        JS_FreeValue(ctx, stream_module);
      } else {
        JS_FreeValue(ctx, stream_module);
      }
    } else {
      JS_FreeValue(ctx, require_fn);
    }
  }

  JS_FreeValue(ctx, global_obj);

  if (!JS_IsFunction(ctx, transform_ctor)) {
    JS_FreeValue(ctx, transform_ctor);
    return JS_ThrowReferenceError(ctx, "Transform class not available");
  }

  // Create Transform instance
  JSValue obj;
  if (JS_IsUndefined(options)) {
    obj = JS_CallConstructor(ctx, transform_ctor, 0, NULL);
  } else {
    JSValue opts_arg = JS_DupValue(ctx, options);
    obj = JS_CallConstructor(ctx, transform_ctor, 1, &opts_arg);
    JS_FreeValue(ctx, opts_arg);
  }
  JS_FreeValue(ctx, transform_ctor);

  if (JS_IsException(obj)) {
    return obj;
  }

  // Parse brotli options
  BrotliOptions opts;
  if (JS_IsUndefined(options) || JS_IsNull(options)) {
    brotli_options_init_defaults(&opts);
  } else if (brotli_parse_options(ctx, options, &opts) < 0) {
    JS_FreeValue(ctx, obj);
    return JS_EXCEPTION;
  }

  // Allocate brotli stream data
  BrotliStreamData bstream_data;
  memset(&bstream_data, 0, sizeof(BrotliStreamData));
  bstream_data.is_compress = is_compress;
  bstream_data.opts = opts;

  if (is_compress) {
    bstream_data.encoder = BrotliEncoderCreateInstance(NULL, NULL, NULL);
    if (!bstream_data.encoder) {
      JS_FreeValue(ctx, obj);
      return JS_ThrowOutOfMemory(ctx);
    }
    // Apply encoder parameters.
    BrotliEncoderSetParameter(bstream_data.encoder, BROTLI_PARAM_MODE, opts.mode);
    BrotliEncoderSetParameter(bstream_data.encoder, BROTLI_PARAM_QUALITY, opts.quality);
    BrotliEncoderSetParameter(bstream_data.encoder, BROTLI_PARAM_LGWIN, opts.lgwin);
    if (opts.lgblock != 0) {
      BrotliEncoderSetParameter(bstream_data.encoder, BROTLI_PARAM_LGBLOCK, opts.lgblock);
    }
  } else {
    bstream_data.decoder = BrotliDecoderCreateInstance(NULL, NULL, NULL);
    if (!bstream_data.decoder) {
      JS_FreeValue(ctx, obj);
      return JS_ThrowOutOfMemory(ctx);
    }
  }

  // Store brotli stream data as a property
  if (set_brotli_stream_data(ctx, obj, &bstream_data) < 0) {
    if (bstream_data.encoder) {
      BrotliEncoderDestroyInstance(bstream_data.encoder);
    }
    if (bstream_data.decoder) {
      BrotliDecoderDestroyInstance(bstream_data.decoder);
    }
    JS_FreeValue(ctx, obj);
    return JS_ThrowOutOfMemory(ctx);
  }

  // Override _transform and _flush methods
  JS_SetPropertyStr(ctx, obj, "_transform",
                    JS_NewCFunction(ctx, brotli_stream_transform, "_transform", 3));
  JS_SetPropertyStr(ctx, obj, "_flush", JS_NewCFunction(ctx, brotli_stream_flush, "_flush", 1));

  // Override end() to work around the JSRT Transform stream not calling
  // _flush(). The custom end() finalizes the brotli encoder/decoder, pushes
  // any remaining output, then delegates to the original end().
  JSValue orig_end = JS_GetPropertyStr(ctx, obj, "end");
  if (JS_IsFunction(ctx, orig_end)) {
    JS_SetPropertyStr(ctx, obj, "_origEnd", orig_end);  // transfers ownership
  } else {
    JS_FreeValue(ctx, orig_end);
  }
  JS_SetPropertyStr(ctx, obj, "end", JS_NewCFunction(ctx, brotli_stream_end, "end", 1));

  return obj;
}

// createBrotliCompress(options)
static JSValue js_create_brotli_compress(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue options = argc > 0 ? argv[0] : JS_UNDEFINED;
  return create_brotli_stream(ctx, true, options);
}

// createBrotliDecompress(options)
static JSValue js_create_brotli_decompress(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue options = argc > 0 ? argv[0] : JS_UNDEFINED;
  return create_brotli_stream(ctx, false, options);
}

// Export brotli stream factory functions
void zlib_export_brotli_streams(JSContext* ctx, JSValue exports) {
  JS_SetPropertyStr(ctx, exports, "createBrotliCompress",
                    JS_NewCFunction(ctx, js_create_brotli_compress, "createBrotliCompress", 1));
  JS_SetPropertyStr(ctx, exports, "createBrotliDecompress",
                    JS_NewCFunction(ctx, js_create_brotli_decompress, "createBrotliDecompress", 1));
}
