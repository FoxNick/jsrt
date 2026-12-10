#include "jsutils.h"

#include <quickjs.h>

#include "macro.h"

/* ------------------------------------------------------------------ */
/* Multi-type binary data extraction helpers                          */
/* (modeled after nginx njs qjs_to_bytes / qjs_bytes_free /           */
/*  qjs_typed_array_data, adapted for jsrt)                           */
/* ------------------------------------------------------------------ */

/*
 * DataView detection helper.
 *
 * QuickJS (as of 2026-06-04) does not expose a C-level JS_IsDataView()
 * predicate. We fall back to JS_IsInstanceOf against the global DataView
 * constructor, then read the .buffer / .byteOffset / .byteLength
 * properties to obtain the backing store. The result is cached per-call
 * only (no global state) so it stays correct even if the global
 * DataView constructor is replaced at runtime.
 */
static int jsrt_get_dataview_buffer(JSContext* ctx, JSValueConst value,
                                    JSValue* pab, size_t* pbyte_offset,
                                    size_t* pbyte_length) {
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue dv_ctor = JS_GetPropertyStr(ctx, global, "DataView");
  JS_FreeValue(ctx, global);

  if (JS_IsException(dv_ctor) || JS_IsUndefined(dv_ctor)) {
    JS_FreeValue(ctx, dv_ctor);
    return -1;
  }

  int is_dv = JS_IsInstanceOf(ctx, value, dv_ctor);
  JS_FreeValue(ctx, dv_ctor);
  if (!is_dv) {
    return -1;
  }

  /* Read .byteOffset and .byteLength as integers */
  JSValue bo = JS_GetPropertyStr(ctx, value, "byteOffset");
  JSValue bl = JS_GetPropertyStr(ctx, value, "byteLength");
  JSValue buf = JS_GetPropertyStr(ctx, value, "buffer");

  if (JS_IsException(bo) || JS_IsException(bl) || JS_IsException(buf)) {
    JS_FreeValue(ctx, bo);
    JS_FreeValue(ctx, bl);
    JS_FreeValue(ctx, buf);
    return -1;
  }

  int64_t off = 0, len = 0;
  JS_ToInt64(ctx, &off, bo);
  JS_ToInt64(ctx, &len, bl);
  JS_FreeValue(ctx, bo);
  JS_FreeValue(ctx, bl);

  *pab = buf; /* transfer ownership to caller */
  *pbyte_offset = (size_t)off;
  *pbyte_length = (size_t)len;
  return 0;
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
   * Guard with a no-side-effect predicate: calling JS_GetArrayBuffer on a
   * non-ArrayBuffer throws a TypeError on QuickJS-NG/turbo engines, which
   * would linger in the context and corrupt unrelated later operations. */
  if (JS_IsArrayBuffer(value)) {
    bytes->start = JS_GetArrayBuffer(ctx, &bytes->length, value);
    if (bytes->start != NULL) {
      bytes->tag = JSRT_BYTES_TAG_OBJECT;
      return 0;
    }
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

  /* 1. TypedArray */
  ab = JS_GetTypedArrayBuffer(ctx, value, &byte_offset, &byte_length, NULL);
  if (!JS_IsException(ab)) {
    data->start = JS_GetArrayBuffer(ctx, &data->length, ab);
    JS_FreeValue(ctx, ab);
    if (data->start == NULL) {
      return JS_EXCEPTION;
    }
    data->start += byte_offset;
    data->length = byte_length;
    return JS_UNDEFINED;
  }

  /* 2. DataView */
  {
    JSValue dv_ab;
    if (jsrt_get_dataview_buffer(ctx, value, &dv_ab, &byte_offset, &byte_length) == 0) {
      data->start = JS_GetArrayBuffer(ctx, &data->length, dv_ab);
      JS_FreeValue(ctx, dv_ab);
      if (data->start == NULL) {
        return JS_EXCEPTION;
      }
      data->start += byte_offset;
      data->length = byte_length;
      return JS_UNDEFINED;
    }
  }

  /* 3. ArrayBuffer / SharedArrayBuffer */
  data->start = JS_GetArrayBuffer(ctx, &data->length, value);
  if (data->start == NULL) {
    return JS_EXCEPTION;
  }
  return JS_UNDEFINED;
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
