#ifndef __JSRT_UTIL_JSUTILS_H__
#define __JSRT_UTIL_JSUTILS_H__

#include <quickjs.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Multi-type binary data extraction helpers.
 *
 * Modeled after nginx njs qjs_to_bytes / qjs_bytes_free / qjs_typed_array_data
 * but adapted for the jsrt runtime. These helpers let every module accept
 * String / TypedArray / DataView / ArrayBuffer / SharedArrayBuffer inputs
 * uniformly, eliminating the ~4 duplicate get_buffer_data implementations
 * and fixing the byteOffset / DataView / strlen bugs they contained.
 */

/* Tag describing where extracted bytes came from. */
typedef enum {
  JSRT_BYTES_TAG_NONE = 0,
  JSRT_BYTES_TAG_STRING,  /* bytes->start is a JS_ToCStringLen result: must jsrt_bytes_free() */
  JSRT_BYTES_TAG_OBJECT,  /* bytes->start points into a JS-managed ArrayBuffer: no free needed */
} jsrt_bytes_tag_t;

/* Result of jsrt_to_bytes. */
typedef struct {
  uint8_t* start;
  size_t length;
  jsrt_bytes_tag_t tag;
} jsrt_bytes_t;

/* Simple string+length pair for typed-array-only extraction. */
typedef struct {
  const uint8_t* start;
  size_t length;
} jsrt_str_t;

/*
 * jsrt_to_bytes - extract a byte view from a JSValue accepting all common
 * binary/textual input types, in priority order:
 *   1. String (including STRING_ROPE)        -> JS_ToCStringLen, tag=STRING
 *   2. TypedArray (Uint8Array/Int32Array/...) -> underlying ArrayBuffer + byteOffset
 *   3. DataView                                -> underlying ArrayBuffer + byteOffset
 *   4. ArrayBuffer / SharedArrayBuffer         -> direct data pointer
 *   5. Fallback: JS_ToString then JS_ToCStringLen, tag=STRING
 *
 * Returns 0 on success (bytes->start != NULL), -1 on failure.
 * When tag==JSRT_BYTES_TAG_STRING the caller MUST call jsrt_bytes_free()
 * to release the C string. When tag==JSRT_BYTES_TAG_OBJECT the pointer is
 * GC-managed and must not be freed.
 */
int jsrt_to_bytes(JSContext* ctx, jsrt_bytes_t* bytes, JSValueConst value);

/* Release resources held by a jsrt_bytes_t. Safe to call on any tag. */
void jsrt_bytes_free(JSContext* ctx, jsrt_bytes_t* bytes);

/*
 * jsrt_typed_array_data - extract the underlying byte pointer+length from
 * TypedArray / DataView / ArrayBuffer only (no string fallback, no
 * JS_ToString conversion). The returned pointer is GC-managed; the caller
 * must NOT free it.
 *
 * Returns JS_UNDEFINED on success (data->start set), JS_EXCEPTION on failure.
 */
JSValue jsrt_typed_array_data(JSContext* ctx, JSValueConst value, jsrt_str_t* data);

/* ---- existing helper ---- */
const char* JSRT_GetTypeofJSValue(JSContext* ctx, JSValue value);

#endif
