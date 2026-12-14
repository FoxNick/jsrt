#include <zlib.h>
#include "../../util/macro.h"
#include "../../util/jsutils.h"
#include "zlib_internal.h"

// Export zlib constants to JavaScript
void zlib_export_constants(JSContext* ctx, JSValue exports) {
  JSValue constants = JS_NewObject(ctx);

  // Compression levels
  JS_SetPropertyStr(ctx, constants, "Z_NO_COMPRESSION", JS_NewInt32(ctx, Z_NO_COMPRESSION));
  JS_SetPropertyStr(ctx, constants, "Z_BEST_SPEED", JS_NewInt32(ctx, Z_BEST_SPEED));
  JS_SetPropertyStr(ctx, constants, "Z_BEST_COMPRESSION", JS_NewInt32(ctx, Z_BEST_COMPRESSION));
  JS_SetPropertyStr(ctx, constants, "Z_DEFAULT_COMPRESSION", JS_NewInt32(ctx, Z_DEFAULT_COMPRESSION));

  // Compression strategy
  JS_SetPropertyStr(ctx, constants, "Z_FILTERED", JS_NewInt32(ctx, Z_FILTERED));
  JS_SetPropertyStr(ctx, constants, "Z_HUFFMAN_ONLY", JS_NewInt32(ctx, Z_HUFFMAN_ONLY));
  JS_SetPropertyStr(ctx, constants, "Z_RLE", JS_NewInt32(ctx, Z_RLE));
  JS_SetPropertyStr(ctx, constants, "Z_FIXED", JS_NewInt32(ctx, Z_FIXED));
  JS_SetPropertyStr(ctx, constants, "Z_DEFAULT_STRATEGY", JS_NewInt32(ctx, Z_DEFAULT_STRATEGY));

  // Flush values
  JS_SetPropertyStr(ctx, constants, "Z_NO_FLUSH", JS_NewInt32(ctx, Z_NO_FLUSH));
  JS_SetPropertyStr(ctx, constants, "Z_PARTIAL_FLUSH", JS_NewInt32(ctx, Z_PARTIAL_FLUSH));
  JS_SetPropertyStr(ctx, constants, "Z_SYNC_FLUSH", JS_NewInt32(ctx, Z_SYNC_FLUSH));
  JS_SetPropertyStr(ctx, constants, "Z_FULL_FLUSH", JS_NewInt32(ctx, Z_FULL_FLUSH));
  JS_SetPropertyStr(ctx, constants, "Z_FINISH", JS_NewInt32(ctx, Z_FINISH));
  JS_SetPropertyStr(ctx, constants, "Z_BLOCK", JS_NewInt32(ctx, Z_BLOCK));
  JS_SetPropertyStr(ctx, constants, "Z_TREES", JS_NewInt32(ctx, Z_TREES));

  // Return codes
  JS_SetPropertyStr(ctx, constants, "Z_OK", JS_NewInt32(ctx, Z_OK));
  JS_SetPropertyStr(ctx, constants, "Z_STREAM_END", JS_NewInt32(ctx, Z_STREAM_END));
  JS_SetPropertyStr(ctx, constants, "Z_NEED_DICT", JS_NewInt32(ctx, Z_NEED_DICT));
  JS_SetPropertyStr(ctx, constants, "Z_ERRNO", JS_NewInt32(ctx, Z_ERRNO));
  JS_SetPropertyStr(ctx, constants, "Z_STREAM_ERROR", JS_NewInt32(ctx, Z_STREAM_ERROR));
  JS_SetPropertyStr(ctx, constants, "Z_DATA_ERROR", JS_NewInt32(ctx, Z_DATA_ERROR));
  JS_SetPropertyStr(ctx, constants, "Z_MEM_ERROR", JS_NewInt32(ctx, Z_MEM_ERROR));
  JS_SetPropertyStr(ctx, constants, "Z_BUF_ERROR", JS_NewInt32(ctx, Z_BUF_ERROR));
  JS_SetPropertyStr(ctx, constants, "Z_VERSION_ERROR", JS_NewInt32(ctx, Z_VERSION_ERROR));

  // Add zlib version
  JSValue versions = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, versions, "zlib", JS_NewString(ctx, ZLIB_VERSION));
  JS_SetPropertyStr(ctx, exports, "versions", versions);

  // Add constants to exports (both as direct properties and as constants object)
  // Direct properties for compatibility
  JSPropertyEnum* props;
  uint32_t prop_count;
  if (JS_GetOwnPropertyNames(ctx, &props, &prop_count, constants, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
    for (uint32_t i = 0; i < prop_count; i++) {
      JSValue key = JS_AtomToString(ctx, props[i].atom);
      const char* key_str = JS_ToCString(ctx, key);
      if (key_str) {
        JSValue val = JS_GetProperty(ctx, constants, props[i].atom);
        JS_SetPropertyStr(ctx, exports, key_str, JS_DupValue(ctx, val));
        JS_FreeValue(ctx, val);
        JS_FreeCString(ctx, key_str);
      }
      JS_FreeValue(ctx, key);
      JS_FreeAtom(ctx, props[i].atom);
    }
    js_free(ctx, props);
  }

  // Also export as constants object
  JS_SetPropertyStr(ctx, exports, "constants", constants);
}

// Node-compatible byte source for zlib.crc32 / zlib.adler32:
// data may be a string (UTF-8) or a Buffer / TypedArray / DataView /
// ArrayBuffer.  A string's C string must stay alive until hashing is done,
// so the caller frees it via the returned `owned_cstr`.
// Returns 0 on success, -1 on type error (with a TypeError pending).
static int zlib_hash_input(JSContext* ctx, JSValueConst value,
                           const uint8_t** data, size_t* len,
                           const char** owned_cstr) {
  *owned_cstr = NULL;
  if (JS_IsString(value)) {
    size_t slen = 0;
    const char* s = JS_ToCStringLen(ctx, &slen, value);
    if (!s) return -1;
    *data = (const uint8_t*)s;
    *len = slen;
    *owned_cstr = s;
    return 0;
  }
  jsrt_str_t view;
  if (JS_IsException(jsrt_typed_array_data(ctx, value, &view))) {
    return -1;
  }
  *data = view.start;
  *len = view.length;
  return 0;
}

// Implement crc32 utility
static JSValue js_zlib_crc32(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "crc32 requires at least 1 argument");
  }

  const uint8_t* data = NULL;
  size_t data_len = 0;
  const char* owned = NULL;
  if (zlib_hash_input(ctx, argv[0], &data, &data_len, &owned) < 0) {
    return JS_ThrowTypeError(ctx, "argument must be a string, Buffer, TypedArray, DataView, or ArrayBuffer");
  }

  uint32_t initial = 0;
  if (argc > 1 && !JS_IsUndefined(argv[1])) {
    if (JS_ToUint32(ctx, &initial, argv[1]) < 0) {
      if (owned) JS_FreeCString(ctx, owned);
      return JS_EXCEPTION;
    }
  }

  uint32_t result = crc32(initial, data, data_len);
  if (owned) JS_FreeCString(ctx, owned);
  return JS_NewUint32(ctx, result);
}

// Implement adler32 utility
static JSValue js_zlib_adler32(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "adler32 requires at least 1 argument");
  }

  const uint8_t* data = NULL;
  size_t data_len = 0;
  const char* owned = NULL;
  if (zlib_hash_input(ctx, argv[0], &data, &data_len, &owned) < 0) {
    return JS_ThrowTypeError(ctx, "argument must be a string, Buffer, TypedArray, DataView, or ArrayBuffer");
  }

  // Get initial value if provided
  uint32_t initial = 1;  // adler32 starts with 1
  if (argc > 1 && !JS_IsUndefined(argv[1])) {
    if (JS_ToUint32(ctx, &initial, argv[1]) < 0) {
      if (owned) JS_FreeCString(ctx, owned);
      return JS_EXCEPTION;
    }
  }

  // Calculate Adler-32
  uint32_t result = adler32(initial, data, data_len);
  if (owned) JS_FreeCString(ctx, owned);

  return JS_NewUint32(ctx, result);
}

// Export utilities
static const JSCFunctionListEntry js_zlib_utils[] = {
    JS_CFUNC_DEF("crc32", 1, js_zlib_crc32),
    JS_CFUNC_DEF("adler32", 1, js_zlib_adler32),
};

void zlib_export_utilities(JSContext* ctx, JSValue exports) {
  JS_SetPropertyFunctionList(ctx, exports, js_zlib_utils, countof(js_zlib_utils));
}

// ---------------------------------------------------------------------------
// Brotli constants
// ---------------------------------------------------------------------------

// Node.js-specific constant (not defined in the brotli C headers).
#ifndef BROTLI_DISABLE_FLUSH_ADAPTER
#define BROTLI_DISABLE_FLUSH_ADAPTER 1
#endif

// Helper: set an integer constant both on the constants object and as a direct
// property of the module exports (mirroring Node.js behaviour).
static void brotli_set_const(JSContext* ctx, JSValue exports, JSValueConst constants, const char* name, int32_t value) {
  JSValue v = JS_NewInt32(ctx, value);
  JS_SetPropertyStr(ctx, (JSValue)constants, name, JS_DupValue(ctx, v));
  JS_SetPropertyStr(ctx, exports, name, v);
}

// Export Brotli constants to JavaScript.
// Adds them to the existing `constants` object (created by zlib_export_constants)
// and also as direct properties on the module exports.
void zlib_export_brotli_constants(JSContext* ctx, JSValue exports) {
  // Fetch (or create) the constants object on exports.
  JSValue constants = JS_GetPropertyStr(ctx, exports, "constants");
  if (JS_IsUndefined(constants) || JS_IsNull(constants)) {
    JS_FreeValue(ctx, constants);
    constants = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, exports, "constants", constants);
    constants = JS_GetPropertyStr(ctx, exports, "constants");
  }

  // Brotli encoder operations
  brotli_set_const(ctx, exports, constants, "BROTLI_OPERATION_PROCESS", BROTLI_OPERATION_PROCESS);
  brotli_set_const(ctx, exports, constants, "BROTLI_OPERATION_FLUSH", BROTLI_OPERATION_FLUSH);
  brotli_set_const(ctx, exports, constants, "BROTLI_OPERATION_FINISH", BROTLI_OPERATION_FINISH);
  brotli_set_const(ctx, exports, constants, "BROTLI_OPERATION_EMIT_METADATA", BROTLI_OPERATION_EMIT_METADATA);

  // Brotli parameters
  brotli_set_const(ctx, exports, constants, "BROTLI_PARAM_MODE", BROTLI_PARAM_MODE);
  brotli_set_const(ctx, exports, constants, "BROTLI_PARAM_QUALITY", BROTLI_PARAM_QUALITY);
  brotli_set_const(ctx, exports, constants, "BROTLI_PARAM_LGWIN", BROTLI_PARAM_LGWIN);
  brotli_set_const(ctx, exports, constants, "BROTLI_PARAM_LGBLOCK", BROTLI_PARAM_LGBLOCK);

  // Brotli compression modes
  brotli_set_const(ctx, exports, constants, "BROTLI_MODE_GENERIC", BROTLI_MODE_GENERIC);
  brotli_set_const(ctx, exports, constants, "BROTLI_MODE_TEXT", BROTLI_MODE_TEXT);
  brotli_set_const(ctx, exports, constants, "BROTLI_MODE_FONT", BROTLI_MODE_FONT);

  // Brotli quality range
  brotli_set_const(ctx, exports, constants, "BROTLI_MIN_QUALITY", BROTLI_MIN_QUALITY);
  brotli_set_const(ctx, exports, constants, "BROTLI_MAX_QUALITY", BROTLI_MAX_QUALITY);
  brotli_set_const(ctx, exports, constants, "BROTLI_DEFAULT_QUALITY", BROTLI_DEFAULT_QUALITY);

  // Brotli window bits range
  brotli_set_const(ctx, exports, constants, "BROTLI_MIN_WINDOW_BITS", BROTLI_MIN_WINDOW_BITS);
  brotli_set_const(ctx, exports, constants, "BROTLI_MAX_WINDOW_BITS", BROTLI_MAX_WINDOW_BITS);
  brotli_set_const(ctx, exports, constants, "BROTLI_LARGE_MAX_WINDOW_BITS", BROTLI_LARGE_MAX_WINDOW_BITS);
  brotli_set_const(ctx, exports, constants, "BROTLI_DEFAULT_WINDOW", BROTLI_DEFAULT_WINDOW);

  // Brotli input block bits range
  brotli_set_const(ctx, exports, constants, "BROTLI_MIN_INPUT_BLOCK_BITS", BROTLI_MIN_INPUT_BLOCK_BITS);
  brotli_set_const(ctx, exports, constants, "BROTLI_MAX_INPUT_BLOCK_BITS", BROTLI_MAX_INPUT_BLOCK_BITS);

  // Node.js-specific
  brotli_set_const(ctx, exports, constants, "BROTLI_DISABLE_FLUSH_ADAPTER", BROTLI_DISABLE_FLUSH_ADAPTER);

  JS_FreeValue(ctx, constants);
}
