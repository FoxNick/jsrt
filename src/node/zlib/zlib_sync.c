#include <stdlib.h>
#include <string.h>
#include "zlib_internal.h"

// Helper: wrap a raw buffer copy into a Uint8Array JSValue (Buffer-like).
// Takes ownership of nothing; copies the data into a new ArrayBuffer.
static JSValue brotli_make_uint8_result(JSContext* ctx, const uint8_t* data, size_t len) {
  JSValue array_buffer = JS_NewArrayBufferCopy(ctx, data, len);
  if (JS_IsException(array_buffer)) {
    return array_buffer;
  }

  JSValue global = JS_GetGlobalObject(ctx);
  JSValue uint8_ctor = JS_GetPropertyStr(ctx, global, "Uint8Array");
  JSValue args[1] = {array_buffer};
  JSValue result = JS_CallConstructor(ctx, uint8_ctor, 1, args);

  JS_FreeValue(ctx, array_buffer);
  JS_FreeValue(ctx, uint8_ctor);
  JS_FreeValue(ctx, global);

  return result;
}

// Synchronous deflate operation
JSValue zlib_deflate_sync(JSContext* ctx, const uint8_t* input, size_t input_len, const ZlibOptions* opts, int format) {
  ZlibContext* zctx = zlib_context_new(ctx);
  if (!zctx) {
    return JS_ThrowOutOfMemory(ctx);
  }

  // Initialize deflate stream
  int ret = zlib_init_deflate(zctx, opts, format);
  if (ret != Z_OK) {
    zlib_context_free(zctx);
    return zlib_throw_error(ctx, ret, "Failed to initialize deflate");
  }

  // Estimate output size (worst case: slightly larger than input)
  size_t output_capacity = deflateBound(&zctx->strm, input_len);
  uint8_t* output_buffer = (uint8_t*)malloc(output_capacity);
  if (!output_buffer) {
    zlib_context_free(zctx);
    return JS_ThrowOutOfMemory(ctx);
  }

  // Set up input and output
  zctx->strm.next_in = (Bytef*)input;
  zctx->strm.avail_in = input_len;
  zctx->strm.next_out = output_buffer;
  zctx->strm.avail_out = output_capacity;

  // Perform compression
  ret = deflate(&zctx->strm, Z_FINISH);
  if (ret != Z_STREAM_END) {
    free(output_buffer);
    zlib_context_free(zctx);
    return zlib_throw_error(ctx, ret, "Deflate failed");
  }

  size_t output_size = zctx->strm.total_out;

  // Create result buffer - just return the ArrayBuffer wrapped as Buffer
  JSValue array_buffer = JS_NewArrayBufferCopy(ctx, output_buffer, output_size);
  free(output_buffer);
  zlib_context_free(zctx);

  if (JS_IsException(array_buffer)) {
    return array_buffer;
  }

  // Wrap in Uint8Array to make it Buffer-like
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue uint8_ctor = JS_GetPropertyStr(ctx, global, "Uint8Array");
  JSValue args[1] = {array_buffer};
  JSValue result = JS_CallConstructor(ctx, uint8_ctor, 1, args);

  JS_FreeValue(ctx, array_buffer);
  JS_FreeValue(ctx, uint8_ctor);
  JS_FreeValue(ctx, global);

  return result;
}

// ---------------------------------------------------------------------------
// Brotli synchronous operations
// ---------------------------------------------------------------------------

// Synchronous Brotli compression (one-shot).
// Uses BrotliEncoderCompress with the configured quality/lgwin/mode.
JSValue brotli_compress_sync(JSContext* ctx, const uint8_t* input, size_t input_len, const BrotliOptions* opts) {
  BrotliOptions defaults;
  if (!opts) {
    brotli_options_init_defaults(&defaults);
    opts = &defaults;
  }

  // Estimate the upper bound for the compressed output.
  // BrotliEncoderMaxCompressedSize returns 0 for input_size == 0.
  size_t output_capacity = BrotliEncoderMaxCompressedSize(input_len);
  if (output_capacity == 0) {
    // Allocate a small buffer for the empty-input case (brotli still emits a
    // minimal valid stream) or as a fallback.
    output_capacity = input_len + 64;
    if (output_capacity < 64) {
      output_capacity = 64;
    }
  }

  uint8_t* output_buffer = (uint8_t*)malloc(output_capacity);
  if (!output_buffer) {
    return JS_ThrowOutOfMemory(ctx);
  }

  size_t encoded_size = output_capacity;
  BROTLI_BOOL ok = BrotliEncoderCompress((int)opts->quality, (int)opts->lgwin, opts->mode, input_len, input,
                                         &encoded_size, output_buffer);

  if (ok != BROTLI_TRUE) {
    free(output_buffer);
    return JS_ThrowInternalError(ctx, "Brotli compression failed");
  }

  JSValue result = brotli_make_uint8_result(ctx, output_buffer, encoded_size);
  free(output_buffer);
  return result;
}

// Synchronous Brotli decompression (streaming, output size unknown).
// Mirrors the jsrt_brotli_decompress_data helper used in src/http/parser.c,
// growing the output buffer dynamically as the decoder produces data.
JSValue brotli_decompress_sync(JSContext* ctx, const uint8_t* input, size_t input_len, const BrotliOptions* opts) {
  BrotliOptions defaults;
  if (!opts) {
    brotli_options_init_defaults(&defaults);
    opts = &defaults;
  }
  (void)opts;  // decoder options are not currently exposed via this path

  BrotliDecoderState* state = BrotliDecoderCreateInstance(NULL, NULL, NULL);
  if (!state) {
    return JS_ThrowOutOfMemory(ctx);
  }

  // Start with a reasonable capacity and grow as needed.
  size_t capacity = input_len * 4;
  if (capacity < 8192) {
    capacity = 8192;
  }
  uint8_t* output = (uint8_t*)malloc(capacity);
  if (!output) {
    BrotliDecoderDestroyInstance(state);
    return JS_ThrowOutOfMemory(ctx);
  }

  const uint8_t* next_in = input;
  size_t available_in = input_len;
  uint8_t* next_out = output;
  size_t available_out = capacity;
  size_t total_out = 0;

  BrotliDecoderResult result;
  do {
    result = BrotliDecoderDecompressStream(state, &available_in, &next_in, &available_out, &next_out, &total_out);

    if (result == BROTLI_DECODER_RESULT_SUCCESS) {
      break;
    }
    if (result == BROTLI_DECODER_RESULT_ERROR) {
      BrotliDecoderDestroyInstance(state);
      free(output);
      return JS_ThrowInternalError(ctx, "Brotli decompression failed");
    }
    // NEEDS_MORE_OUTPUT: grow the output buffer.
    if (result == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT) {
      size_t written = (size_t)(next_out - output);
      size_t new_capacity = capacity * 2;
      uint8_t* new_output = (uint8_t*)realloc(output, new_capacity);
      if (!new_output) {
        BrotliDecoderDestroyInstance(state);
        free(output);
        return JS_ThrowOutOfMemory(ctx);
      }
      output = new_output;
      next_out = output + written;
      available_out = new_capacity - written;
      capacity = new_capacity;
    }
    // NEEDS_MORE_INPUT with no input left means the stream is incomplete.
    if (result == BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT && available_in == 0) {
      BrotliDecoderDestroyInstance(state);
      free(output);
      return JS_ThrowInternalError(ctx, "Brotli decompression failed: incomplete stream");
    }
  } while (result != BROTLI_DECODER_RESULT_SUCCESS);

  BrotliDecoderDestroyInstance(state);

  JSValue ret = brotli_make_uint8_result(ctx, output, total_out);
  free(output);
  return ret;
}

// Synchronous inflate operation
JSValue zlib_inflate_sync(JSContext* ctx, const uint8_t* input, size_t input_len, const ZlibOptions* opts, int format) {
  ZlibContext* zctx = zlib_context_new(ctx);
  if (!zctx) {
    return JS_ThrowOutOfMemory(ctx);
  }

  // Initialize inflate stream
  int ret = zlib_init_inflate(zctx, opts, format);
  if (ret != Z_OK) {
    zlib_context_free(zctx);
    return zlib_throw_error(ctx, ret, "Failed to initialize inflate");
  }

  // Use chunk-based decompression since we don't know output size
  size_t chunk_size = opts ? opts->chunkSize : 16 * 1024;
  size_t output_capacity = chunk_size;
  uint8_t* output_buffer = (uint8_t*)malloc(output_capacity);
  if (!output_buffer) {
    zlib_context_free(zctx);
    return JS_ThrowOutOfMemory(ctx);
  }

  size_t output_size = 0;

  // Set up input
  zctx->strm.next_in = (Bytef*)input;
  zctx->strm.avail_in = input_len;

  // Decompress in chunks
  do {
    // Ensure we have space
    if (output_size + chunk_size > output_capacity) {
      output_capacity = output_capacity * 2;
      uint8_t* new_buffer = (uint8_t*)realloc(output_buffer, output_capacity);
      if (!new_buffer) {
        free(output_buffer);
        zlib_context_free(zctx);
        return JS_ThrowOutOfMemory(ctx);
      }
      output_buffer = new_buffer;
    }

    zctx->strm.next_out = output_buffer + output_size;
    zctx->strm.avail_out = chunk_size;

    ret = inflate(&zctx->strm, Z_NO_FLUSH);

    if (ret != Z_OK && ret != Z_STREAM_END) {
      free(output_buffer);
      zlib_context_free(zctx);
      return zlib_throw_error(ctx, ret, "Inflate failed");
    }

    output_size += (chunk_size - zctx->strm.avail_out);

  } while (ret != Z_STREAM_END);

  // Create result buffer - just return the ArrayBuffer wrapped as Uint8Array
  JSValue array_buffer = JS_NewArrayBufferCopy(ctx, output_buffer, output_size);
  free(output_buffer);
  zlib_context_free(zctx);

  if (JS_IsException(array_buffer)) {
    return array_buffer;
  }

  // Wrap in Uint8Array to make it Buffer-like
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue uint8_ctor = JS_GetPropertyStr(ctx, global, "Uint8Array");
  JSValue args[1] = {array_buffer};
  JSValue result = JS_CallConstructor(ctx, uint8_ctor, 1, args);

  JS_FreeValue(ctx, array_buffer);
  JS_FreeValue(ctx, uint8_ctor);
  JS_FreeValue(ctx, global);

  return result;
}
