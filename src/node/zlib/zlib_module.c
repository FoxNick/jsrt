#include <string.h>
#include "../../util/macro.h"
#include "../../util/jsutils.h"
#include "../node_modules.h"
#include "zlib_internal.h"

// ---------------------------------------------------------------------------
// Binary input extraction is handled by the shared jsrt_typed_array_data
// helper (src/util/jsutils.c), which correctly honours byteOffset for
// TypedArray / DataView / ArrayBuffer views. The previous local
// get_buffer_data helper ignored byteOffset, corrupting subarray inputs.
// Node.js zlib only accepts Buffer / TypedArray, so the typed-array-only
// helper (no string fallback) is used.
// ---------------------------------------------------------------------------

// gzipSync implementation
static JSValue js_zlib_gzip_sync(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "gzipSync requires at least 1 argument");
  }

  jsrt_str_t input_data;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &input_data))) {
    return JS_ThrowTypeError(ctx, "argument must be a Buffer, TypedArray, DataView, or ArrayBuffer");
  }
  const uint8_t* input = input_data.start;
  size_t input_len = input_data.length;

  ZlibOptions opts;
  if (argc > 1 && zlib_parse_options(ctx, argv[1], &opts) < 0) {
    return JS_EXCEPTION;
  } else if (argc <= 1) {
    zlib_options_init_defaults(&opts);
  }

  JSValue result = zlib_deflate_sync(ctx, input, input_len, &opts, ZLIB_FORMAT_GZIP);

  if (argc > 1) {
    zlib_options_cleanup(&opts);
  }

  return result;
}

// gunzipSync implementation
static JSValue js_zlib_gunzip_sync(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "gunzipSync requires at least 1 argument");
  }

  jsrt_str_t input_data;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &input_data))) {
    return JS_ThrowTypeError(ctx, "argument must be a Buffer, TypedArray, DataView, or ArrayBuffer");
  }
  const uint8_t* input = input_data.start;
  size_t input_len = input_data.length;

  ZlibOptions opts;
  if (argc > 1 && zlib_parse_options(ctx, argv[1], &opts) < 0) {
    return JS_EXCEPTION;
  } else if (argc <= 1) {
    zlib_options_init_defaults(&opts);
  }

  JSValue result = zlib_inflate_sync(ctx, input, input_len, &opts, ZLIB_FORMAT_GZIP);

  if (argc > 1) {
    zlib_options_cleanup(&opts);
  }

  return result;
}

// deflateSync implementation
static JSValue js_zlib_deflate_sync(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "deflateSync requires at least 1 argument");
  }

  jsrt_str_t input_data;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &input_data))) {
    return JS_ThrowTypeError(ctx, "argument must be a Buffer, TypedArray, DataView, or ArrayBuffer");
  }
  const uint8_t* input = input_data.start;
  size_t input_len = input_data.length;

  ZlibOptions opts;
  if (argc > 1 && zlib_parse_options(ctx, argv[1], &opts) < 0) {
    return JS_EXCEPTION;
  } else if (argc <= 1) {
    zlib_options_init_defaults(&opts);
  }

  JSValue result = zlib_deflate_sync(ctx, input, input_len, &opts, ZLIB_FORMAT_DEFLATE);

  if (argc > 1) {
    zlib_options_cleanup(&opts);
  }

  return result;
}

// inflateSync implementation
static JSValue js_zlib_inflate_sync(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "inflateSync requires at least 1 argument");
  }

  jsrt_str_t input_data;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &input_data))) {
    return JS_ThrowTypeError(ctx, "argument must be a Buffer, TypedArray, DataView, or ArrayBuffer");
  }
  const uint8_t* input = input_data.start;
  size_t input_len = input_data.length;

  ZlibOptions opts;
  if (argc > 1 && zlib_parse_options(ctx, argv[1], &opts) < 0) {
    return JS_EXCEPTION;
  } else if (argc <= 1) {
    zlib_options_init_defaults(&opts);
  }

  JSValue result = zlib_inflate_sync(ctx, input, input_len, &opts, ZLIB_FORMAT_DEFLATE);

  if (argc > 1) {
    zlib_options_cleanup(&opts);
  }

  return result;
}

// deflateRawSync implementation
static JSValue js_zlib_deflate_raw_sync(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "deflateRawSync requires at least 1 argument");
  }

  jsrt_str_t input_data;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &input_data))) {
    return JS_ThrowTypeError(ctx, "argument must be a Buffer, TypedArray, DataView, or ArrayBuffer");
  }
  const uint8_t* input = input_data.start;
  size_t input_len = input_data.length;

  ZlibOptions opts;
  if (argc > 1 && zlib_parse_options(ctx, argv[1], &opts) < 0) {
    return JS_EXCEPTION;
  } else if (argc <= 1) {
    zlib_options_init_defaults(&opts);
  }

  JSValue result = zlib_deflate_sync(ctx, input, input_len, &opts, ZLIB_FORMAT_RAW);

  if (argc > 1) {
    zlib_options_cleanup(&opts);
  }

  return result;
}

// inflateRawSync implementation
static JSValue js_zlib_inflate_raw_sync(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "inflateRawSync requires at least 1 argument");
  }

  jsrt_str_t input_data;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &input_data))) {
    return JS_ThrowTypeError(ctx, "argument must be a Buffer, TypedArray, DataView, or ArrayBuffer");
  }
  const uint8_t* input = input_data.start;
  size_t input_len = input_data.length;

  ZlibOptions opts;
  if (argc > 1 && zlib_parse_options(ctx, argv[1], &opts) < 0) {
    return JS_EXCEPTION;
  } else if (argc <= 1) {
    zlib_options_init_defaults(&opts);
  }

  JSValue result = zlib_inflate_sync(ctx, input, input_len, &opts, ZLIB_FORMAT_RAW);

  if (argc > 1) {
    zlib_options_cleanup(&opts);
  }

  return result;
}

// unzipSync implementation (auto-detect gzip or deflate)
static JSValue js_zlib_unzip_sync(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "unzipSync requires at least 1 argument");
  }

  jsrt_str_t input_data;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &input_data))) {
    return JS_ThrowTypeError(ctx, "argument must be a Buffer, TypedArray, DataView, or ArrayBuffer");
  }
  const uint8_t* input = input_data.start;
  size_t input_len = input_data.length;

  ZlibOptions opts;
  if (argc > 1 && zlib_parse_options(ctx, argv[1], &opts) < 0) {
    return JS_EXCEPTION;
  } else if (argc <= 1) {
    zlib_options_init_defaults(&opts);
  }

  // Use windowBits + 32 to auto-detect gzip or deflate format
  // This is a special zlib feature
  opts.windowBits = 15 + 32;  // Enable auto-detection

  JSValue result = zlib_inflate_sync(ctx, input, input_len, &opts, ZLIB_FORMAT_DEFLATE);

  if (argc > 1) {
    zlib_options_cleanup(&opts);
  }

  return result;
}

// gzip async implementation
static JSValue js_zlib_gzip(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "gzip requires at least 2 arguments");
  }

  jsrt_str_t input_data;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &input_data))) {
    return JS_ThrowTypeError(ctx, "argument must be a Buffer, TypedArray, DataView, or ArrayBuffer");
  }
  const uint8_t* input = input_data.start;
  size_t input_len = input_data.length;

  // Check if second arg is options or callback
  JSValue callback;
  ZlibOptions opts;
  if (argc == 2) {
    // buffer, callback
    callback = argv[1];
    zlib_options_init_defaults(&opts);
  } else {
    // buffer, options, callback
    if (zlib_parse_options(ctx, argv[1], &opts) < 0) {
      return JS_EXCEPTION;
    }
    callback = argv[2];
  }

  if (!JS_IsFunction(ctx, callback)) {
    if (argc > 2) {
      zlib_options_cleanup(&opts);
    }
    return JS_ThrowTypeError(ctx, "callback must be a function");
  }

  JSValue result = zlib_async_deflate(ctx, input, input_len, &opts, ZLIB_FORMAT_GZIP, callback);

  if (argc > 2) {
    zlib_options_cleanup(&opts);
  }

  return result;
}

// gunzip async implementation
static JSValue js_zlib_gunzip(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "gunzip requires at least 2 arguments");
  }

  jsrt_str_t input_data;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &input_data))) {
    return JS_ThrowTypeError(ctx, "argument must be a Buffer, TypedArray, DataView, or ArrayBuffer");
  }
  const uint8_t* input = input_data.start;
  size_t input_len = input_data.length;

  // Check if second arg is options or callback
  JSValue callback;
  ZlibOptions opts;
  if (argc == 2) {
    // buffer, callback
    callback = argv[1];
    zlib_options_init_defaults(&opts);
  } else {
    // buffer, options, callback
    if (zlib_parse_options(ctx, argv[1], &opts) < 0) {
      return JS_EXCEPTION;
    }
    callback = argv[2];
  }

  if (!JS_IsFunction(ctx, callback)) {
    if (argc > 2) {
      zlib_options_cleanup(&opts);
    }
    return JS_ThrowTypeError(ctx, "callback must be a function");
  }

  JSValue result = zlib_async_inflate(ctx, input, input_len, &opts, ZLIB_FORMAT_GZIP, callback);

  if (argc > 2) {
    zlib_options_cleanup(&opts);
  }

  return result;
}

// deflate async implementation
static JSValue js_zlib_deflate(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "deflate requires at least 2 arguments");
  }

  jsrt_str_t input_data;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &input_data))) {
    return JS_ThrowTypeError(ctx, "argument must be a Buffer, TypedArray, DataView, or ArrayBuffer");
  }
  const uint8_t* input = input_data.start;
  size_t input_len = input_data.length;

  // Check if second arg is options or callback
  JSValue callback;
  ZlibOptions opts;
  if (argc == 2) {
    callback = argv[1];
    zlib_options_init_defaults(&opts);
  } else {
    if (zlib_parse_options(ctx, argv[1], &opts) < 0) {
      return JS_EXCEPTION;
    }
    callback = argv[2];
  }

  if (!JS_IsFunction(ctx, callback)) {
    if (argc > 2) {
      zlib_options_cleanup(&opts);
    }
    return JS_ThrowTypeError(ctx, "callback must be a function");
  }

  JSValue result = zlib_async_deflate(ctx, input, input_len, &opts, ZLIB_FORMAT_DEFLATE, callback);

  if (argc > 2) {
    zlib_options_cleanup(&opts);
  }

  return result;
}

// inflate async implementation
static JSValue js_zlib_inflate(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "inflate requires at least 2 arguments");
  }

  jsrt_str_t input_data;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &input_data))) {
    return JS_ThrowTypeError(ctx, "argument must be a Buffer, TypedArray, DataView, or ArrayBuffer");
  }
  const uint8_t* input = input_data.start;
  size_t input_len = input_data.length;

  // Check if second arg is options or callback
  JSValue callback;
  ZlibOptions opts;
  if (argc == 2) {
    callback = argv[1];
    zlib_options_init_defaults(&opts);
  } else {
    if (zlib_parse_options(ctx, argv[1], &opts) < 0) {
      return JS_EXCEPTION;
    }
    callback = argv[2];
  }

  if (!JS_IsFunction(ctx, callback)) {
    if (argc > 2) {
      zlib_options_cleanup(&opts);
    }
    return JS_ThrowTypeError(ctx, "callback must be a function");
  }

  JSValue result = zlib_async_inflate(ctx, input, input_len, &opts, ZLIB_FORMAT_DEFLATE, callback);

  if (argc > 2) {
    zlib_options_cleanup(&opts);
  }

  return result;
}

// deflateRaw async implementation
static JSValue js_zlib_deflate_raw(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "deflateRaw requires at least 2 arguments");
  }

  jsrt_str_t input_data;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &input_data))) {
    return JS_ThrowTypeError(ctx, "argument must be a Buffer, TypedArray, DataView, or ArrayBuffer");
  }
  const uint8_t* input = input_data.start;
  size_t input_len = input_data.length;

  JSValue callback;
  ZlibOptions opts;
  if (argc == 2) {
    callback = argv[1];
    zlib_options_init_defaults(&opts);
  } else {
    if (zlib_parse_options(ctx, argv[1], &opts) < 0) {
      return JS_EXCEPTION;
    }
    callback = argv[2];
  }

  if (!JS_IsFunction(ctx, callback)) {
    if (argc > 2) {
      zlib_options_cleanup(&opts);
    }
    return JS_ThrowTypeError(ctx, "callback must be a function");
  }

  JSValue result = zlib_async_deflate(ctx, input, input_len, &opts, ZLIB_FORMAT_RAW, callback);

  if (argc > 2) {
    zlib_options_cleanup(&opts);
  }

  return result;
}

// inflateRaw async implementation
static JSValue js_zlib_inflate_raw(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "inflateRaw requires at least 2 arguments");
  }

  jsrt_str_t input_data;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &input_data))) {
    return JS_ThrowTypeError(ctx, "argument must be a Buffer, TypedArray, DataView, or ArrayBuffer");
  }
  const uint8_t* input = input_data.start;
  size_t input_len = input_data.length;

  JSValue callback;
  ZlibOptions opts;
  if (argc == 2) {
    callback = argv[1];
    zlib_options_init_defaults(&opts);
  } else {
    if (zlib_parse_options(ctx, argv[1], &opts) < 0) {
      return JS_EXCEPTION;
    }
    callback = argv[2];
  }

  if (!JS_IsFunction(ctx, callback)) {
    if (argc > 2) {
      zlib_options_cleanup(&opts);
    }
    return JS_ThrowTypeError(ctx, "callback must be a function");
  }

  JSValue result = zlib_async_inflate(ctx, input, input_len, &opts, ZLIB_FORMAT_RAW, callback);

  if (argc > 2) {
    zlib_options_cleanup(&opts);
  }

  return result;
}

// unzip async implementation
static JSValue js_zlib_unzip(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "unzip requires at least 2 arguments");
  }

  jsrt_str_t input_data;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &input_data))) {
    return JS_ThrowTypeError(ctx, "argument must be a Buffer, TypedArray, DataView, or ArrayBuffer");
  }
  const uint8_t* input = input_data.start;
  size_t input_len = input_data.length;

  JSValue callback;
  ZlibOptions opts;
  if (argc == 2) {
    callback = argv[1];
    zlib_options_init_defaults(&opts);
  } else {
    if (zlib_parse_options(ctx, argv[1], &opts) < 0) {
      return JS_EXCEPTION;
    }
    callback = argv[2];
  }

  if (!JS_IsFunction(ctx, callback)) {
    if (argc > 2) {
      zlib_options_cleanup(&opts);
    }
    return JS_ThrowTypeError(ctx, "callback must be a function");
  }

  // Use windowBits + 32 for auto-detection
  opts.windowBits = 15 + 32;

  JSValue result = zlib_async_inflate(ctx, input, input_len, &opts, ZLIB_FORMAT_DEFLATE, callback);

  if (argc > 2) {
    zlib_options_cleanup(&opts);
  }

  return result;
}

// ---------------------------------------------------------------------------
// Brotli compression/decompression wrappers
// ---------------------------------------------------------------------------

// brotliCompressSync(buffer, options)
static JSValue js_zlib_brotli_compress_sync(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "brotliCompressSync requires at least 1 argument");
  }

  jsrt_str_t input_data;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &input_data))) {
    return JS_ThrowTypeError(ctx, "argument must be a Buffer, TypedArray, DataView, or ArrayBuffer");
  }
  const uint8_t* input = input_data.start;
  size_t input_len = input_data.length;

  BrotliOptions opts;
  if (argc > 1 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1])) {
    if (brotli_parse_options(ctx, argv[1], &opts) < 0) {
      return JS_EXCEPTION;
    }
  } else {
    brotli_options_init_defaults(&opts);
  }

  return brotli_compress_sync(ctx, input, input_len, &opts);
}

// brotliDecompressSync(buffer, options)
static JSValue js_zlib_brotli_decompress_sync(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "brotliDecompressSync requires at least 1 argument");
  }

  jsrt_str_t input_data;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &input_data))) {
    return JS_ThrowTypeError(ctx, "argument must be a Buffer, TypedArray, DataView, or ArrayBuffer");
  }
  const uint8_t* input = input_data.start;
  size_t input_len = input_data.length;

  BrotliOptions opts;
  if (argc > 1 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1])) {
    if (brotli_parse_options(ctx, argv[1], &opts) < 0) {
      return JS_EXCEPTION;
    }
  } else {
    brotli_options_init_defaults(&opts);
  }

  return brotli_decompress_sync(ctx, input, input_len, &opts);
}

// brotliCompress(buffer, options, callback) / brotliCompress(buffer, callback)
static JSValue js_zlib_brotli_compress(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "brotliCompress requires at least 2 arguments");
  }

  jsrt_str_t input_data;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &input_data))) {
    return JS_ThrowTypeError(ctx, "argument must be a Buffer, TypedArray, DataView, or ArrayBuffer");
  }
  const uint8_t* input = input_data.start;
  size_t input_len = input_data.length;

  JSValue callback;
  BrotliOptions opts;
  if (argc == 2) {
    // buffer, callback
    callback = argv[1];
    brotli_options_init_defaults(&opts);
  } else {
    // buffer, options, callback
    if (brotli_parse_options(ctx, argv[1], &opts) < 0) {
      return JS_EXCEPTION;
    }
    callback = argv[2];
  }

  if (!JS_IsFunction(ctx, callback)) {
    return JS_ThrowTypeError(ctx, "callback must be a function");
  }

  return brotli_async_compress(ctx, input, input_len, &opts, callback);
}

// brotliDecompress(buffer, options, callback) / brotliDecompress(buffer, callback)
static JSValue js_zlib_brotli_decompress(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "brotliDecompress requires at least 2 arguments");
  }

  jsrt_str_t input_data;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &input_data))) {
    return JS_ThrowTypeError(ctx, "argument must be a Buffer, TypedArray, DataView, or ArrayBuffer");
  }
  const uint8_t* input = input_data.start;
  size_t input_len = input_data.length;

  JSValue callback;
  BrotliOptions opts;
  if (argc == 2) {
    // buffer, callback
    callback = argv[1];
    brotli_options_init_defaults(&opts);
  } else {
    // buffer, options, callback
    if (brotli_parse_options(ctx, argv[1], &opts) < 0) {
      return JS_EXCEPTION;
    }
    callback = argv[2];
  }

  if (!JS_IsFunction(ctx, callback)) {
    return JS_ThrowTypeError(ctx, "callback must be a function");
  }

  return brotli_async_decompress(ctx, input, input_len, &opts, callback);
}

static const JSCFunctionListEntry js_zlib_funcs[] = {
    JS_CFUNC_DEF("gzipSync", 1, js_zlib_gzip_sync),
    JS_CFUNC_DEF("gunzipSync", 1, js_zlib_gunzip_sync),
    JS_CFUNC_DEF("deflateSync", 1, js_zlib_deflate_sync),
    JS_CFUNC_DEF("inflateSync", 1, js_zlib_inflate_sync),
    JS_CFUNC_DEF("deflateRawSync", 1, js_zlib_deflate_raw_sync),
    JS_CFUNC_DEF("inflateRawSync", 1, js_zlib_inflate_raw_sync),
    JS_CFUNC_DEF("unzipSync", 1, js_zlib_unzip_sync),
    JS_CFUNC_DEF("gzip", 2, js_zlib_gzip),
    JS_CFUNC_DEF("gunzip", 2, js_zlib_gunzip),
    JS_CFUNC_DEF("deflate", 2, js_zlib_deflate),
    JS_CFUNC_DEF("inflate", 2, js_zlib_inflate),
    JS_CFUNC_DEF("deflateRaw", 2, js_zlib_deflate_raw),
    JS_CFUNC_DEF("inflateRaw", 2, js_zlib_inflate_raw),
    JS_CFUNC_DEF("unzip", 2, js_zlib_unzip),
    JS_CFUNC_DEF("brotliCompressSync", 1, js_zlib_brotli_compress_sync),
    JS_CFUNC_DEF("brotliDecompressSync", 1, js_zlib_brotli_decompress_sync),
    JS_CFUNC_DEF("brotliCompress", 2, js_zlib_brotli_compress),
    JS_CFUNC_DEF("brotliDecompress", 2, js_zlib_brotli_decompress),
};

static int js_zlib_init_module(JSContext* ctx, JSModuleDef* m) {
  return JS_SetModuleExportList(ctx, m, js_zlib_funcs, countof(js_zlib_funcs));
}

int js_node_zlib_init(JSContext* ctx, JSModuleDef* m) {
  JSValue zlib_module = JSRT_InitNodeZlib(ctx);
  if (JS_IsException(zlib_module)) {
    return -1;
  }

  // Synchronous and asynchronous compression/decompression functions
  JS_SetModuleExport(ctx, m, "gzip", JS_GetPropertyStr(ctx, zlib_module, "gzip"));
  JS_SetModuleExport(ctx, m, "gunzip", JS_GetPropertyStr(ctx, zlib_module, "gunzip"));
  JS_SetModuleExport(ctx, m, "deflate", JS_GetPropertyStr(ctx, zlib_module, "deflate"));
  JS_SetModuleExport(ctx, m, "inflate", JS_GetPropertyStr(ctx, zlib_module, "inflate"));
  JS_SetModuleExport(ctx, m, "deflateRaw", JS_GetPropertyStr(ctx, zlib_module, "deflateRaw"));
  JS_SetModuleExport(ctx, m, "inflateRaw", JS_GetPropertyStr(ctx, zlib_module, "inflateRaw"));
  JS_SetModuleExport(ctx, m, "unzip", JS_GetPropertyStr(ctx, zlib_module, "unzip"));
  JS_SetModuleExport(ctx, m, "gzipSync", JS_GetPropertyStr(ctx, zlib_module, "gzipSync"));
  JS_SetModuleExport(ctx, m, "gunzipSync", JS_GetPropertyStr(ctx, zlib_module, "gunzipSync"));
  JS_SetModuleExport(ctx, m, "deflateSync", JS_GetPropertyStr(ctx, zlib_module, "deflateSync"));
  JS_SetModuleExport(ctx, m, "inflateSync", JS_GetPropertyStr(ctx, zlib_module, "inflateSync"));
  JS_SetModuleExport(ctx, m, "deflateRawSync", JS_GetPropertyStr(ctx, zlib_module, "deflateRawSync"));
  JS_SetModuleExport(ctx, m, "inflateRawSync", JS_GetPropertyStr(ctx, zlib_module, "inflateRawSync"));
  JS_SetModuleExport(ctx, m, "unzipSync", JS_GetPropertyStr(ctx, zlib_module, "unzipSync"));

  // Utility functions
  JS_SetModuleExport(ctx, m, "crc32", JS_GetPropertyStr(ctx, zlib_module, "crc32"));
  JS_SetModuleExport(ctx, m, "adler32", JS_GetPropertyStr(ctx, zlib_module, "adler32"));

  // Stream creation functions
  JS_SetModuleExport(ctx, m, "createGzip", JS_GetPropertyStr(ctx, zlib_module, "createGzip"));
  JS_SetModuleExport(ctx, m, "createGunzip", JS_GetPropertyStr(ctx, zlib_module, "createGunzip"));
  JS_SetModuleExport(ctx, m, "createDeflate", JS_GetPropertyStr(ctx, zlib_module, "createDeflate"));
  JS_SetModuleExport(ctx, m, "createInflate", JS_GetPropertyStr(ctx, zlib_module, "createInflate"));
  JS_SetModuleExport(ctx, m, "createDeflateRaw", JS_GetPropertyStr(ctx, zlib_module, "createDeflateRaw"));
  JS_SetModuleExport(ctx, m, "createInflateRaw", JS_GetPropertyStr(ctx, zlib_module, "createInflateRaw"));
  JS_SetModuleExport(ctx, m, "createUnzip", JS_GetPropertyStr(ctx, zlib_module, "createUnzip"));

  // Brotli stream creation functions
  JS_SetModuleExport(ctx, m, "createBrotliCompress", JS_GetPropertyStr(ctx, zlib_module, "createBrotliCompress"));
  JS_SetModuleExport(ctx, m, "createBrotliDecompress", JS_GetPropertyStr(ctx, zlib_module, "createBrotliDecompress"));

  // Brotli synchronous and asynchronous functions
  JS_SetModuleExport(ctx, m, "brotliCompressSync", JS_GetPropertyStr(ctx, zlib_module, "brotliCompressSync"));
  JS_SetModuleExport(ctx, m, "brotliDecompressSync", JS_GetPropertyStr(ctx, zlib_module, "brotliDecompressSync"));
  JS_SetModuleExport(ctx, m, "brotliCompress", JS_GetPropertyStr(ctx, zlib_module, "brotliCompress"));
  JS_SetModuleExport(ctx, m, "brotliDecompress", JS_GetPropertyStr(ctx, zlib_module, "brotliDecompress"));

  // Constants and versions objects
  JS_SetModuleExport(ctx, m, "constants", JS_GetPropertyStr(ctx, zlib_module, "constants"));
  JS_SetModuleExport(ctx, m, "versions", JS_GetPropertyStr(ctx, zlib_module, "versions"));

  // Direct Z_* constant exports
  JS_SetModuleExport(ctx, m, "Z_NO_COMPRESSION", JS_GetPropertyStr(ctx, zlib_module, "Z_NO_COMPRESSION"));
  JS_SetModuleExport(ctx, m, "Z_BEST_SPEED", JS_GetPropertyStr(ctx, zlib_module, "Z_BEST_SPEED"));
  JS_SetModuleExport(ctx, m, "Z_BEST_COMPRESSION", JS_GetPropertyStr(ctx, zlib_module, "Z_BEST_COMPRESSION"));
  JS_SetModuleExport(ctx, m, "Z_DEFAULT_COMPRESSION",
                     JS_GetPropertyStr(ctx, zlib_module, "Z_DEFAULT_COMPRESSION"));
  JS_SetModuleExport(ctx, m, "Z_FILTERED", JS_GetPropertyStr(ctx, zlib_module, "Z_FILTERED"));
  JS_SetModuleExport(ctx, m, "Z_HUFFMAN_ONLY", JS_GetPropertyStr(ctx, zlib_module, "Z_HUFFMAN_ONLY"));
  JS_SetModuleExport(ctx, m, "Z_RLE", JS_GetPropertyStr(ctx, zlib_module, "Z_RLE"));
  JS_SetModuleExport(ctx, m, "Z_FIXED", JS_GetPropertyStr(ctx, zlib_module, "Z_FIXED"));
  JS_SetModuleExport(ctx, m, "Z_DEFAULT_STRATEGY", JS_GetPropertyStr(ctx, zlib_module, "Z_DEFAULT_STRATEGY"));
  JS_SetModuleExport(ctx, m, "Z_NO_FLUSH", JS_GetPropertyStr(ctx, zlib_module, "Z_NO_FLUSH"));
  JS_SetModuleExport(ctx, m, "Z_PARTIAL_FLUSH", JS_GetPropertyStr(ctx, zlib_module, "Z_PARTIAL_FLUSH"));
  JS_SetModuleExport(ctx, m, "Z_SYNC_FLUSH", JS_GetPropertyStr(ctx, zlib_module, "Z_SYNC_FLUSH"));
  JS_SetModuleExport(ctx, m, "Z_FULL_FLUSH", JS_GetPropertyStr(ctx, zlib_module, "Z_FULL_FLUSH"));
  JS_SetModuleExport(ctx, m, "Z_FINISH", JS_GetPropertyStr(ctx, zlib_module, "Z_FINISH"));
  JS_SetModuleExport(ctx, m, "Z_BLOCK", JS_GetPropertyStr(ctx, zlib_module, "Z_BLOCK"));
  JS_SetModuleExport(ctx, m, "Z_TREES", JS_GetPropertyStr(ctx, zlib_module, "Z_TREES"));
  JS_SetModuleExport(ctx, m, "Z_OK", JS_GetPropertyStr(ctx, zlib_module, "Z_OK"));
  JS_SetModuleExport(ctx, m, "Z_STREAM_END", JS_GetPropertyStr(ctx, zlib_module, "Z_STREAM_END"));
  JS_SetModuleExport(ctx, m, "Z_NEED_DICT", JS_GetPropertyStr(ctx, zlib_module, "Z_NEED_DICT"));
  JS_SetModuleExport(ctx, m, "Z_ERRNO", JS_GetPropertyStr(ctx, zlib_module, "Z_ERRNO"));
  JS_SetModuleExport(ctx, m, "Z_STREAM_ERROR", JS_GetPropertyStr(ctx, zlib_module, "Z_STREAM_ERROR"));
  JS_SetModuleExport(ctx, m, "Z_DATA_ERROR", JS_GetPropertyStr(ctx, zlib_module, "Z_DATA_ERROR"));
  JS_SetModuleExport(ctx, m, "Z_MEM_ERROR", JS_GetPropertyStr(ctx, zlib_module, "Z_MEM_ERROR"));
  JS_SetModuleExport(ctx, m, "Z_BUF_ERROR", JS_GetPropertyStr(ctx, zlib_module, "Z_BUF_ERROR"));
  JS_SetModuleExport(ctx, m, "Z_VERSION_ERROR", JS_GetPropertyStr(ctx, zlib_module, "Z_VERSION_ERROR"));

  // Direct BROTLI_* constant exports
  JS_SetModuleExport(ctx, m, "BROTLI_OPERATION_PROCESS", JS_GetPropertyStr(ctx, zlib_module, "BROTLI_OPERATION_PROCESS"));
  JS_SetModuleExport(ctx, m, "BROTLI_OPERATION_FLUSH", JS_GetPropertyStr(ctx, zlib_module, "BROTLI_OPERATION_FLUSH"));
  JS_SetModuleExport(ctx, m, "BROTLI_OPERATION_FINISH", JS_GetPropertyStr(ctx, zlib_module, "BROTLI_OPERATION_FINISH"));
  JS_SetModuleExport(ctx, m, "BROTLI_OPERATION_EMIT_METADATA",
                     JS_GetPropertyStr(ctx, zlib_module, "BROTLI_OPERATION_EMIT_METADATA"));
  JS_SetModuleExport(ctx, m, "BROTLI_PARAM_MODE", JS_GetPropertyStr(ctx, zlib_module, "BROTLI_PARAM_MODE"));
  JS_SetModuleExport(ctx, m, "BROTLI_MODE_GENERIC", JS_GetPropertyStr(ctx, zlib_module, "BROTLI_MODE_GENERIC"));
  JS_SetModuleExport(ctx, m, "BROTLI_MODE_TEXT", JS_GetPropertyStr(ctx, zlib_module, "BROTLI_MODE_TEXT"));
  JS_SetModuleExport(ctx, m, "BROTLI_MODE_FONT", JS_GetPropertyStr(ctx, zlib_module, "BROTLI_MODE_FONT"));
  JS_SetModuleExport(ctx, m, "BROTLI_PARAM_QUALITY", JS_GetPropertyStr(ctx, zlib_module, "BROTLI_PARAM_QUALITY"));
  JS_SetModuleExport(ctx, m, "BROTLI_MIN_QUALITY", JS_GetPropertyStr(ctx, zlib_module, "BROTLI_MIN_QUALITY"));
  JS_SetModuleExport(ctx, m, "BROTLI_MAX_QUALITY", JS_GetPropertyStr(ctx, zlib_module, "BROTLI_MAX_QUALITY"));
  JS_SetModuleExport(ctx, m, "BROTLI_DEFAULT_QUALITY", JS_GetPropertyStr(ctx, zlib_module, "BROTLI_DEFAULT_QUALITY"));
  JS_SetModuleExport(ctx, m, "BROTLI_PARAM_LGWIN", JS_GetPropertyStr(ctx, zlib_module, "BROTLI_PARAM_LGWIN"));
  JS_SetModuleExport(ctx, m, "BROTLI_MIN_WINDOW_BITS", JS_GetPropertyStr(ctx, zlib_module, "BROTLI_MIN_WINDOW_BITS"));
  JS_SetModuleExport(ctx, m, "BROTLI_MAX_WINDOW_BITS", JS_GetPropertyStr(ctx, zlib_module, "BROTLI_MAX_WINDOW_BITS"));
  JS_SetModuleExport(ctx, m, "BROTLI_LARGE_MAX_WINDOW_BITS",
                     JS_GetPropertyStr(ctx, zlib_module, "BROTLI_LARGE_MAX_WINDOW_BITS"));
  JS_SetModuleExport(ctx, m, "BROTLI_DEFAULT_WINDOW", JS_GetPropertyStr(ctx, zlib_module, "BROTLI_DEFAULT_WINDOW"));
  JS_SetModuleExport(ctx, m, "BROTLI_PARAM_LGBLOCK", JS_GetPropertyStr(ctx, zlib_module, "BROTLI_PARAM_LGBLOCK"));
  JS_SetModuleExport(ctx, m, "BROTLI_MIN_INPUT_BLOCK_BITS",
                     JS_GetPropertyStr(ctx, zlib_module, "BROTLI_MIN_INPUT_BLOCK_BITS"));
  JS_SetModuleExport(ctx, m, "BROTLI_MAX_INPUT_BLOCK_BITS",
                     JS_GetPropertyStr(ctx, zlib_module, "BROTLI_MAX_INPUT_BLOCK_BITS"));
  JS_SetModuleExport(ctx, m, "BROTLI_DISABLE_FLUSH_ADAPTER",
                     JS_GetPropertyStr(ctx, zlib_module, "BROTLI_DISABLE_FLUSH_ADAPTER"));

  // Export the whole module as default
  JS_SetModuleExport(ctx, m, "default", JS_DupValue(ctx, zlib_module));

  JS_FreeValue(ctx, zlib_module);
  return 0;
}

JSModuleDef* js_node_zlib_init_module(JSContext* ctx, const char* module_name) {
  JSModuleDef* m = JS_NewCModule(ctx, module_name, js_zlib_init_module);
  if (!m)
    return NULL;
  JS_AddModuleExportList(ctx, m, js_zlib_funcs, countof(js_zlib_funcs));
  return m;
}

JSValue JSRT_InitNodeZlib(JSContext* ctx) {
  JSValue exports = JS_NewObject(ctx);
  if (JS_IsException(exports))
    return JS_EXCEPTION;

  JS_SetPropertyFunctionList(ctx, exports, js_zlib_funcs, countof(js_zlib_funcs));

  // Export constants and utilities
  zlib_export_constants(ctx, exports);
  zlib_export_utilities(ctx, exports);

  // Export brotli constants (added to the same constants object)
  zlib_export_brotli_constants(ctx, exports);

  // Export stream classes (C implementation)
  zlib_export_streams(ctx, exports);

  // Export brotli stream classes
  zlib_export_brotli_streams(ctx, exports);

  return exports;
}
