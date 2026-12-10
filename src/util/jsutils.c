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
 * Use the engine-native JS_IsDataView() predicate (a side-effect-free
 * class_id check exported by QuickJS-NG/turbo). This replaces the old
 * hand-rolled "globalThis.DataView + JS_IsInstanceOf" approach, which was
 * slower and could be spoofed or broken when the global DataView constructor
 * was monkey-patched or when the value came from another realm.
 *
 * QuickJS-NG/turbo does not export a C-level JS_GetDataViewBuffer(), so the
 * three built-in accessors (.buffer/.byteOffset/.byteLength) are still read
 * here. Given the class_id is already confirmed, these are native getters
 * with no user-script side effects.
 */
static int jsrt_get_dataview_buffer(JSContext* ctx, JSValueConst value,
                                    JSValue* pab, size_t* pbyte_offset,
                                    size_t* pbyte_length) {
  if (!JS_IsDataView(value)) {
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
  int ok = 1;
  if (JS_ToInt64(ctx, &off, bo) < 0) ok = 0;
  if (JS_ToInt64(ctx, &len, bl) < 0) ok = 0;
  JS_FreeValue(ctx, bo);
  JS_FreeValue(ctx, bl);

  if (!ok) {
    JS_FreeValue(ctx, buf);
    /* JS_ToInt64 may have left an exception in ctx; clear it so it cannot
     * leak into a later, unrelated operation. */
    JS_FreeValue(ctx, JS_GetException(ctx));
    return -1;
  }

  *pab = buf; /* transfer ownership to caller */
  *pbyte_offset = (size_t)off;
  *pbyte_length = (size_t)len;
  return 0;
}

/*
 * Fetch the raw data pointer of an ArrayBuffer or SharedArrayBuffer without
 * leaving a residual exception behind for wrong-typed inputs.
 *
 * JS_GetArrayBuffer() accepts BOTH the ARRAY_BUFFER and SHARED_ARRAY_BUFFER
 * class ids in this engine, but this build exports no JS_IsSharedArrayBuffer()
 * and JS_IsArrayBuffer() matches only ARRAY_BUFFER. Garding with the latter
 * would therefore drop SharedArrayBuffer inputs (a behaviour regression).
 * Instead we probe with JS_GetArrayBuffer() itself and, on failure, clear the
 * "ArrayBuffer object expected" TypeError it raises. JS_GetException() is
 * safe to call even when no exception is pending (it returns JS_UNDEFINED).
 */
static uint8_t* jsrt_array_buffer_data(JSContext* ctx, JSValueConst value,
                                       size_t* plength) {
  uint8_t* data = JS_GetArrayBuffer(ctx, plength, value);
  if (data == NULL) {
    JS_FreeValue(ctx, JS_GetException(ctx));
    *plength = 0;
  }
  return data;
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
