#include "jsutils.h"

#include <quickjs.h>
#include <stdio.h>

#include "macro.h"

/* ------------------------------------------------------------------ */
/* Multi-type binary data extraction helpers                          */
/* (modeled after nginx njs qjs_to_bytes / qjs_bytes_free /           */
/*  qjs_typed_array_data, adapted for jsrt)                           */
/* ------------------------------------------------------------------ */

/*
 * DataView backing-store extraction, entirely via engine-native APIs.
 *
 * JS_IsDataView() is a side-effect-free class_id check; JS_GetDataViewBuffer()
 * (backported into this QuickJS-Turbo build) reads [[ViewedArrayBuffer]],
 * byteOffset and byteLength in one C call and performs the detached/OOB
 * check internally (dataview_is_oob). This replaces the previous hand-rolled
 * "globalThis.DataView + JS_IsInstanceOf + 3 property reads + 2 ToInt64"
 * sequence, which was slower and could be spoofed/broken by monkey-patching
 * the global DataView or by cross-realm values.
 *
 * JS_GetDataViewBuffer() throws a TypeError for a non-DataView, so the
 * JS_IsDataView() guard is required first to keep the probe side-effect-free.
 */
static int jsrt_get_dataview_buffer(JSContext* ctx, JSValueConst value,
                                    JSValue* pab, size_t* pbyte_offset,
                                    size_t* pbyte_length) {
  if (!JS_IsDataView(value)) {
    return -1;
  }
  JSValue buf = JS_GetDataViewBuffer(ctx, value, pbyte_offset, pbyte_length, NULL);
  if (JS_IsException(buf)) {
    JS_FreeValue(ctx, buf);
    return -1;
  }
  *pab = buf; /* transfer ownership to caller */
  return 0;
}

/*
 * Fetch the raw data pointer of an ArrayBuffer or SharedArrayBuffer.
 *
 * In this engine JS_IsArrayBuffer() matches BOTH the ARRAY_BUFFER and
 * SHARED_ARRAY_BUFFER class ids, so it is a correct no-side-effect guard for
 * JS_GetArrayBuffer() (which accepts the same two class ids). Guarding avoids
 * the "ArrayBuffer object expected" TypeError that a wrong-type probe would
 * otherwise leave pending in ctx — the same class of bug as the catvod
 * regression.
 */
static uint8_t* jsrt_array_buffer_data(JSContext* ctx, JSValueConst value,
                                       size_t* plength) {
  if (!JS_IsArrayBuffer(value)) {
    return NULL;
  }
  return JS_GetArrayBuffer(ctx, plength, value);
}

int jsrt_to_bytes(JSContext* ctx, jsrt_bytes_t* bytes, JSValueConst value) {
  size_t byte_offset, byte_length;
  JSValue ab, val;

  bytes->start = NULL;
  bytes->length = 0;
  bytes->tag = JSRT_BYTES_TAG_NONE;

  /* 1. String (incl. STRING_ROPE) -> direct C string */
  if (JS_IsString(value)) {
    bytes->tag = JSRT_BYTES_TAG_STRING;
    bytes->start = (uint8_t*)JS_ToCStringLen(ctx, &bytes->length, value);
    return (bytes->start != NULL) ? 0 : -1;
  }

  /* 2. TypedArray -> underlying ArrayBuffer + byteOffset.
   * QuickJS has no JS_IsTypedArray predicate; JS_GetTypedArrayBuffer
   * returns JS_EXCEPTION for non-typed-array values, which we use as the
   * detection test. */
  if (JS_IsTypedArray(value)) {
    ab = JS_GetTypedArrayBuffer(ctx, value, &byte_offset, &byte_length, NULL);
    if (!JS_IsException(ab)) {
      bytes->start = JS_GetArrayBuffer(ctx, &bytes->length, ab);
      JS_FreeValue(ctx, ab);
      if (bytes->start != NULL) {
        bytes->tag = JSRT_BYTES_TAG_OBJECT;
        bytes->start += byte_offset;
        bytes->length = byte_length;
        return 0;
      }
    }
  }

  /* 3. DataView -> underlying ArrayBuffer + byteOffset */
  {
    JSValue dv_ab;
    if (jsrt_get_dataview_buffer(ctx, value, &dv_ab, &byte_offset, &byte_length) == 0) {
      bytes->start = JS_GetArrayBuffer(ctx, &bytes->length, dv_ab);
      JS_FreeValue(ctx, dv_ab);
      if (bytes->start != NULL) {
        bytes->tag = JSRT_BYTES_TAG_OBJECT;
        bytes->start += byte_offset;
        bytes->length = byte_length;
        return 0;
      }
    }
  }

  /* 4. ArrayBuffer / SharedArrayBuffer -> direct data pointer.
   * Probe with JS_GetArrayBuffer itself: it accepts both AB and SAB, and the
   * helper clears the "ArrayBuffer object expected" TypeError it raises for
   * any other type, so no exception lingers in ctx (same class of bug as the
   * catvod regression) while SharedArrayBuffer support is preserved. */
  bytes->start = jsrt_array_buffer_data(ctx, value, &bytes->length);
  if (bytes->start != NULL) {
    bytes->tag = JSRT_BYTES_TAG_OBJECT;
    return 0;
  }

  /* 5. Fallback: convert to string then take C string */
  val = JS_ToString(ctx, value);
  if (JS_IsException(val)) {
    return -1;
  }

  bytes->tag = JSRT_BYTES_TAG_STRING;
  bytes->start = (uint8_t*)JS_ToCStringLen(ctx, &bytes->length, val);
  JS_FreeValue(ctx, val);

  return (bytes->start != NULL) ? 0 : -1;
}

void jsrt_bytes_free(JSContext* ctx, jsrt_bytes_t* bytes) {
  if (bytes->tag == JSRT_BYTES_TAG_STRING) {
    JS_FreeCString(ctx, (char*)bytes->start);
  }
  bytes->start = NULL;
  bytes->length = 0;
  bytes->tag = JSRT_BYTES_TAG_NONE;
}

JSValue jsrt_typed_array_data(JSContext* ctx, JSValueConst value, jsrt_str_t* data) {
  size_t byte_offset, byte_length;
  JSValue ab;

  data->start = NULL;
  data->length = 0;

  /* 1. TypedArray.
   * Guard with a no-side-effect predicate: on QuickJS-NG/turbo,
   * JS_GetTypedArrayBuffer() throws a TypeError for non-typed-array values.
   * Using a wrong-type input as an implicit probe leaves that exception
   * pending in ctx and corrupts unrelated later operations. */
  if (JS_IsTypedArray(value)) {
    ab = JS_GetTypedArrayBuffer(ctx, value, &byte_offset, &byte_length, NULL);
    if (!JS_IsException(ab)) {
      data->start = JS_GetArrayBuffer(ctx, &data->length, ab);
      JS_FreeValue(ctx, ab);
      if (data->start != NULL) {
        data->start += byte_offset;
        data->length = byte_length;
        return JS_UNDEFINED;
      }
    }
    return JS_EXCEPTION;
  }

  /* 2. DataView */
  {
    JSValue dv_ab;
    if (jsrt_get_dataview_buffer(ctx, value, &dv_ab, &byte_offset, &byte_length) == 0) {
      data->start = JS_GetArrayBuffer(ctx, &data->length, dv_ab);
      JS_FreeValue(ctx, dv_ab);
      if (data->start != NULL) {
        data->start += byte_offset;
        data->length = byte_length;
        return JS_UNDEFINED;
      }
      return JS_EXCEPTION;
    }
  }

  /* 3. ArrayBuffer / SharedArrayBuffer.
   * Probe via jsrt_array_buffer_data(): accepts both AB and SAB and clears
   * the wrong-type TypeError on failure, so no exception lingers in ctx. */
  data->start = jsrt_array_buffer_data(ctx, value, &data->length);
  if (data->start != NULL) {
    return JS_UNDEFINED;
  }

  return JS_EXCEPTION;
}

/* ------------------------------------------------------------------ */
/* Cached compilation of embedded helper JS                            */
/* ------------------------------------------------------------------ */

/* Non-enumerable, configurable, writable — hidden from Object.keys and
 * from JSON/enumeration, so it cannot affect user-visible global shape.
 * CONFIGURABLE lets a later full re-init overwrite the slot if needed. */
#define JSRT_CACHED_FN_PROP_FLAGS (JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE)

JSValue jsrt_cached_fn(JSContext* ctx, const char* cache_key,
                       const char* source, size_t source_len,
                       const char* filename) {
  /* Cache slot name: prefixed to avoid collision with user globals. */
  char prop[128];
  size_t n = (size_t)snprintf(prop, sizeof(prop), "\x01jsrt.fn.%s", cache_key);
  if (n >= sizeof(prop)) {
    /* Extremely long key (never happens with our fixed keys): fall back
     * to compiling every time rather than risk a truncated key. */
    return JS_Eval(ctx, source, source_len, filename, JS_EVAL_TYPE_GLOBAL);
  }

  JSValue global = JS_GetGlobalObject(ctx);
  JSValue cached = JS_GetPropertyStr(ctx, global, prop);
  if (JS_IsFunction(ctx, cached)) {
    JS_FreeValue(ctx, global);
    return cached; /* new reference from GetPropertyStr, caller owns it */
  }
  JS_FreeValue(ctx, cached); /* undefined or tampered value */

  JSValue fn = JS_Eval(ctx, source, source_len, filename, JS_EVAL_TYPE_GLOBAL);
  if (!JS_IsException(fn)) {
    /* JS_DefinePropertyValueStr CONSUMES its `val` argument (calls
     * JS_FreeValue internally). Duplicate so the cache slot gets its own
     * reference and `fn` stays valid to return to the caller. */
    JS_DefinePropertyValueStr(ctx, global, prop, JS_DupValue(ctx, fn),
                              JSRT_CACHED_FN_PROP_FLAGS);
  }
  JS_FreeValue(ctx, global);
  return fn;
}

/* ------------------------------------------------------------------ */
/* Existing helper                                                    */
/* ------------------------------------------------------------------ */

const char* JSRT_GetTypeofJSValue(JSContext* ctx, JSValue value) {
  uint32_t tag = JS_VALUE_GET_NORM_TAG(value);
  switch (tag) {
    case JS_TAG_BIG_INT:
    case JS_TAG_SHORT_BIG_INT:
      return "bigint";
    case JS_TAG_INT:
    case JS_TAG_FLOAT64:
      return "number";
    case JS_TAG_UNDEFINED:
      return "undefined";
    case JS_TAG_BOOL:
      return "boolean";
    case JS_TAG_STRING:
      return "string";
    case JS_TAG_OBJECT: {
      if (JS_IsFunction(ctx, value)) {
        return "function";
      } else {
        goto obj_type;
      }
    } break;
    case JS_TAG_NULL:
    obj_type:
      return "object";
    case JS_TAG_SYMBOL:
      return "symbol";
    default:
      return "unknown";
  }
}
