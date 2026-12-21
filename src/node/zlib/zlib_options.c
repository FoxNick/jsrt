#include <stdlib.h>
#include <string.h>
#include "../../util/macro.h"
#include "zlib_internal.h"

// Initialize default options
void zlib_options_init_defaults(ZlibOptions* opts) {
  opts->level = Z_DEFAULT_COMPRESSION;
  opts->windowBits = 15;  // Default window size
  opts->memLevel = 8;     // Default memory level
  opts->strategy = Z_DEFAULT_STRATEGY;
  opts->chunkSize = 16 * 1024;  // 16KB default chunk size
  opts->flush = Z_NO_FLUSH;
  opts->finishFlush = Z_FINISH;
  opts->has_dictionary = false;
  opts->dictionary = NULL;
  opts->dictionary_len = 0;
}

// Parse options from JSValue
int zlib_parse_options(JSContext* ctx, JSValue opts_val, ZlibOptions* opts) {
  // Initialize with defaults first
  zlib_options_init_defaults(opts);

  // If no options provided, use defaults
  if (JS_IsUndefined(opts_val) || JS_IsNull(opts_val)) {
    return 0;
  }

  // Options must be an object
  if (!JS_IsObject(opts_val)) {
    JS_ThrowTypeError(ctx, "options must be an object");
    return -1;
  }

  JSValue val;

  // Parse level (0-9, or -1 for default)
  val = JS_GetPropertyStr(ctx, opts_val, "level");
  if (!JS_IsUndefined(val) && !JS_IsNull(val)) {
    int32_t level;
    if (JS_ToInt32(ctx, &level, val) < 0) {
      JS_FreeValue(ctx, val);
      return -1;
    }
    if (level < -1 || level > 9) {
      JS_FreeValue(ctx, val);
      JS_ThrowRangeError(ctx, "level must be between -1 and 9");
      return -1;
    }
    opts->level = level;
  }
  JS_FreeValue(ctx, val);

  // Parse windowBits (Node.js semantics):
  //   8..15                base window size
  //   16..30               +16: gzip format
  //   32..46               +32: auto-detect (zlib or gzip) — used by unzipSync
  //   47                   max: 15+32 auto-detect
  //   negative             raw deflate (zlib requires abs >= 8)
  val = JS_GetPropertyStr(ctx, opts_val, "windowBits");
  if (!JS_IsUndefined(val) && !JS_IsNull(val)) {
    int32_t windowBits;
    if (JS_ToInt32(ctx, &windowBits, val) < 0) {
      JS_FreeValue(ctx, val);
      return -1;
    }
    int32_t base = abs(windowBits);
    int32_t flags = base & ~15;  // 16 (gzip) and 32 (auto-detect) bits
    int32_t bits = base & 15;
    if (flags > 32 || (flags == 0 && bits < 8)) {
      JS_FreeValue(ctx, val);
      JS_ThrowRangeError(ctx, "windowBits must be between 8 and 15");
      return -1;
    }
    opts->windowBits = windowBits;
  }
  JS_FreeValue(ctx, val);

  // Parse memLevel (1-9)
  val = JS_GetPropertyStr(ctx, opts_val, "memLevel");
  if (!JS_IsUndefined(val) && !JS_IsNull(val)) {
    int32_t memLevel;
    if (JS_ToInt32(ctx, &memLevel, val) < 0) {
      JS_FreeValue(ctx, val);
      return -1;
    }
    if (memLevel < 1 || memLevel > 9) {
      JS_FreeValue(ctx, val);
      JS_ThrowRangeError(ctx, "memLevel must be between 1 and 9");
      return -1;
    }
    opts->memLevel = memLevel;
  }
  JS_FreeValue(ctx, val);

  // Parse strategy
  val = JS_GetPropertyStr(ctx, opts_val, "strategy");
  if (!JS_IsUndefined(val) && !JS_IsNull(val)) {
    int32_t strategy;
    if (JS_ToInt32(ctx, &strategy, val) < 0) {
      JS_FreeValue(ctx, val);
      return -1;
    }
    opts->strategy = strategy;
  }
  JS_FreeValue(ctx, val);

  // Parse chunkSize
  val = JS_GetPropertyStr(ctx, opts_val, "chunkSize");
  if (!JS_IsUndefined(val) && !JS_IsNull(val)) {
    int64_t chunkSize;
    if (JS_ToInt64(ctx, &chunkSize, val) < 0) {
      JS_FreeValue(ctx, val);
      return -1;
    }
    if (chunkSize <= 0) {
      JS_FreeValue(ctx, val);
      JS_ThrowRangeError(ctx, "chunkSize must be positive");
      return -1;
    }
    opts->chunkSize = (size_t)chunkSize;
  }
  JS_FreeValue(ctx, val);

  return 0;
}

// Clean up options
void zlib_options_cleanup(ZlibOptions* opts) {
  if (opts->dictionary) {
    free(opts->dictionary);
    opts->dictionary = NULL;
  }
  opts->dictionary_len = 0;
  opts->has_dictionary = false;
}

// ---------------------------------------------------------------------------
// Brotli options
// ---------------------------------------------------------------------------

// Initialize default Brotli options
void brotli_options_init_defaults(BrotliOptions* opts) {
  opts->quality = BROTLI_DEFAULT_QUALITY;   // 11
  opts->lgwin = BROTLI_DEFAULT_WINDOW;      // 22
  opts->lgblock = 0;                         // unset (let encoder choose)
  opts->mode = BROTLI_MODE_GENERIC;
  opts->flush = BROTLI_OPERATION_PROCESS;
  opts->finishFlush = BROTLI_OPERATION_FINISH;
  opts->chunkSize = 16 * 1024;              // 16KB default chunk size
  opts->disable_flush_adapter = 0;
}

// Parse a single integer property from a JS object by name.
// Returns 0 on success (and stores the value), -1 if the property is absent,
// or throws and returns -2 on error.
static int brotli_get_int_property(JSContext* ctx, JSValueConst obj, const char* name, int32_t min, int32_t max,
                                   int32_t* out) {
  JSValue val = JS_GetPropertyStr(ctx, obj, name);
  if (JS_IsUndefined(val) || JS_IsNull(val)) {
    JS_FreeValue(ctx, val);
    return -1;
  }
  int32_t v;
  if (JS_ToInt32(ctx, &v, val) < 0) {
    JS_FreeValue(ctx, val);
    return -2;
  }
  JS_FreeValue(ctx, val);
  if (min > 0 || max > 0) {
    if (v < min || v > max) {
      JS_ThrowRangeError(ctx, "%s must be between %d and %d", name, min, max);
      return -2;
    }
  }
  *out = v;
  return 0;
}

// Parse Brotli options from a JSValue.
// Accepts the standard Node.js Brotli options object:
//   - flush (default BROTLI_OPERATION_PROCESS)
//   - finishFlush (default BROTLI_OPERATION_FINISH)
//   - chunkSize (default 16384)
//   - disableEndOnFlush / disable_flush_adapter
//   - params: { [BROTLI_PARAM_MODE]: .., [BROTLI_PARAM_QUALITY]: ..,
//               [BROTLI_PARAM_LGWIN]: .., [BROTLI_PARAM_LGBLOCK]: .. }
int brotli_parse_options(JSContext* ctx, JSValue opts_val, BrotliOptions* opts) {
  // Initialize with defaults first
  brotli_options_init_defaults(opts);

  // If no options provided, use defaults
  if (JS_IsUndefined(opts_val) || JS_IsNull(opts_val)) {
    return 0;
  }

  // Options must be an object
  if (!JS_IsObject(opts_val)) {
    JS_ThrowTypeError(ctx, "options must be an object");
    return -1;
  }

  int32_t tmp;
  int rc;

  // Parse flush
  rc = brotli_get_int_property(ctx, opts_val, "flush", 0, 3, &tmp);
  if (rc == 0) {
    opts->flush = tmp;
  } else if (rc == -2) {
    return -1;
  }

  // Parse finishFlush
  rc = brotli_get_int_property(ctx, opts_val, "finishFlush", 0, 3, &tmp);
  if (rc == 0) {
    opts->finishFlush = tmp;
  } else if (rc == -2) {
    return -1;
  }

  // Parse chunkSize
  JSValue val = JS_GetPropertyStr(ctx, opts_val, "chunkSize");
  if (!JS_IsUndefined(val) && !JS_IsNull(val)) {
    int64_t chunkSize;
    if (JS_ToInt64(ctx, &chunkSize, val) < 0) {
      JS_FreeValue(ctx, val);
      return -1;
    }
    if (chunkSize <= 0) {
      JS_FreeValue(ctx, val);
      JS_ThrowRangeError(ctx, "chunkSize must be positive");
      return -1;
    }
    opts->chunkSize = (size_t)chunkSize;
  }
  JS_FreeValue(ctx, val);

  // Parse params object (Node.js uses numeric keys matching BROTLI_PARAM_*).
  // We also accept friendly string keys: "mode", "quality", "lgwin", "lgblock".
  JSValue params = JS_GetPropertyStr(ctx, opts_val, "params");
  if (!JS_IsUndefined(params) && !JS_IsNull(params)) {
    if (!JS_IsObject(params)) {
      JS_FreeValue(ctx, params);
      JS_ThrowTypeError(ctx, "params must be an object");
      return -1;
    }

    // Enumerate properties to handle numeric keys (BROTLI_PARAM_*).
    JSPropertyEnum* props;
    uint32_t prop_count;
    if (JS_GetOwnPropertyNames(ctx, &props, &prop_count, params,
                               JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
      for (uint32_t i = 0; i < prop_count; i++) {
        JSValue key = JS_AtomToString(ctx, props[i].atom);
        JSValue pval = JS_GetProperty(ctx, params, props[i].atom);

        const char* key_str = JS_ToCString(ctx, key);
        if (key_str && !JS_IsUndefined(pval) && !JS_IsNull(pval)) {
          int32_t param_id = -1;
          // Try to parse the key as a number (BROTLI_PARAM_* value).
          if (JS_ToInt32(ctx, &param_id, key) == 0) {
            int32_t v;
            if (JS_ToInt32(ctx, &v, pval) == 0) {
              switch (param_id) {
                case BROTLI_PARAM_MODE:
                  if (v >= 0 && v <= 2) {
                    opts->mode = (BrotliEncoderMode)v;
                  }
                  break;
                case BROTLI_PARAM_QUALITY:
                  if (v >= BROTLI_MIN_QUALITY && v <= BROTLI_MAX_QUALITY) {
                    opts->quality = (uint32_t)v;
                  }
                  break;
                case BROTLI_PARAM_LGWIN:
                  if (v >= BROTLI_MIN_WINDOW_BITS && v <= BROTLI_LARGE_MAX_WINDOW_BITS) {
                    opts->lgwin = (uint32_t)v;
                  }
                  break;
                case BROTLI_PARAM_LGBLOCK:
                  if (v >= BROTLI_MIN_INPUT_BLOCK_BITS && v <= BROTLI_MAX_INPUT_BLOCK_BITS) {
                    opts->lgblock = (uint32_t)v;
                  }
                  break;
                default:
                  // Unknown brotli parameter - ignore for forward compatibility.
                  break;
              }
            }
          }
          JS_FreeCString(ctx, key_str);
        }
        JS_FreeValue(ctx, pval);
        JS_FreeValue(ctx, key);
        JS_FreeAtom(ctx, props[i].atom);
      }
      js_free(ctx, props);
    }
  }
  JS_FreeValue(ctx, params);

  return 0;
}
