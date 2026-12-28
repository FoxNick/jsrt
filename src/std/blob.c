#include "blob.h"

#include <quickjs.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../util/debug.h"
#include "../util/jsutils.h"

// Forward declare class ID
__thread JSClassID JSRT_BlobClassID;

// Blob implementation
//
// File reuses the same class ID and opaque struct as Blob so that all the Blob
// accessors (size, type, slice, text, arrayBuffer, stream) keep working
// transparently for File instances. The `name`/`lastModified` fields are only
// meaningful for File; plain Blob instances keep them as NULL/0 and do not
// expose them through getters.
typedef struct {
  uint8_t* data;
  size_t size;
  char* type;
  char* name;            // File name (NULL for plain Blob)
  int64_t lastModified;  // File lastModified (0 for plain Blob)
} JSRT_Blob;

static void JSRT_BlobFinalize(JSRuntime* rt, JSValue val) {
  JSRT_Blob* blob = JS_GetOpaque(val, JSRT_BlobClassID);
  if (blob) {
    free(blob->data);
    free(blob->type);
    free(blob->name);
    free(blob);
  }
}

static JSClassDef JSRT_BlobClass = {
    .class_name = "Blob",
    .finalizer = JSRT_BlobFinalize,
};

static JSValue JSRT_BlobConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  JSRT_Blob* blob = malloc(sizeof(JSRT_Blob));
  blob->data = NULL;
  blob->size = 0;
  blob->type = strdup("");  // Default empty type
  blob->name = NULL;        // Plain Blob has no name
  blob->lastModified = 0;

  // Handle array parameter
  if (argc > 0 && JS_IsArray(ctx, argv[0])) {
    JSValue length_val = JS_GetPropertyStr(ctx, argv[0], "length");
    uint32_t length;
    JS_ToUint32(ctx, &length, length_val);
    JS_FreeValue(ctx, length_val);

    size_t total_size = 0;
    uint8_t** parts = NULL;
    size_t* part_sizes = NULL;

    if (length > 0) {
      parts = malloc(length * sizeof(uint8_t*));
      part_sizes = malloc(length * sizeof(size_t));

      // Process each array element
      for (uint32_t i = 0; i < length; i++) {
        JSValue element = JS_GetPropertyUint32(ctx, argv[0], i);

        // Check if it's another Blob first (via the opaque pointer) so we
        // don't accidentally stringify it via the jsrt_to_bytes fallback.
        JSRT_Blob* nested_blob = NULL;
        if (JS_IsObject(element)) {
          nested_blob = JS_GetOpaque(element, JSRT_BlobClassID);
        }

        if (nested_blob) {
          parts[i] = malloc(nested_blob->size);
          if (parts[i]) {
            memcpy(parts[i], nested_blob->data, nested_blob->size);
            part_sizes[i] = nested_blob->size;
            total_size += nested_blob->size;
          } else {
            parts[i] = NULL;
            part_sizes[i] = 0;
          }
        } else {
          // Use the unified helper to handle String/TypedArray/DataView/
          // ArrayBuffer/fallback uniformly. This replaces the previous
          // strlen-bugged String branch and the byteOffset-ignoring
          // TypedArray branch, and adds DataView support.
          jsrt_bytes_t bytes;
          if (jsrt_to_bytes(ctx, &bytes, element) != 0 || bytes.start == NULL) {
            parts[i] = NULL;
            part_sizes[i] = 0;
          } else {
            parts[i] = malloc(bytes.length);
            if (parts[i]) {
              memcpy(parts[i], bytes.start, bytes.length);
              part_sizes[i] = bytes.length;
              total_size += bytes.length;
            } else {
              parts[i] = NULL;
              part_sizes[i] = 0;
            }
          }
          jsrt_bytes_free(ctx, &bytes);
        }

        JS_FreeValue(ctx, element);
      }

      // Combine all parts
      if (total_size > 0) {
        blob->data = malloc(total_size);
        size_t offset = 0;
        for (uint32_t i = 0; i < length; i++) {
          if (parts[i] && part_sizes[i] > 0) {
            memcpy(blob->data + offset, parts[i], part_sizes[i]);
            offset += part_sizes[i];
          }
          free(parts[i]);
        }
        blob->size = total_size;
      }

      free(parts);
      free(part_sizes);
    }
  }

  // Handle options parameter
  if (argc > 1 && JS_IsObject(argv[1])) {
    JSValue type_val = JS_GetPropertyStr(ctx, argv[1], "type");
    if (!JS_IsUndefined(type_val) && JS_IsString(type_val)) {
      const char* type_str = JS_ToCString(ctx, type_val);
      free(blob->type);
      blob->type = strdup(type_str);
      JS_FreeCString(ctx, type_str);
    }
    JS_FreeValue(ctx, type_val);
  }

  JSValue obj = JS_NewObjectClass(ctx, JSRT_BlobClassID);
  JS_SetOpaque(obj, blob);
  return obj;
}

static JSValue JSRT_BlobGetSize(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Blob* blob = JS_GetOpaque(this_val, JSRT_BlobClassID);
  if (!blob) {
    return JS_EXCEPTION;
  }
  return JS_NewInt64(ctx, (int64_t)blob->size);
}

static JSValue JSRT_BlobGetType(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Blob* blob = JS_GetOpaque(this_val, JSRT_BlobClassID);
  if (!blob) {
    return JS_EXCEPTION;
  }
  return JS_NewString(ctx, blob->type);
}

static JSValue JSRT_BlobSlice(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Blob* blob = JS_GetOpaque(this_val, JSRT_BlobClassID);
  if (!blob) {
    return JS_EXCEPTION;
  }

  int64_t start = 0, end = blob->size;

  if (argc > 0 && !JS_IsUndefined(argv[0])) {
    JS_ToInt64(ctx, &start, argv[0]);
  }

  if (argc > 1 && !JS_IsUndefined(argv[1])) {
    JS_ToInt64(ctx, &end, argv[1]);
  }

  // Normalize indices
  if (start < 0)
    start = blob->size + start;
  if (end < 0)
    end = blob->size + end;
  if (start < 0)
    start = 0;
  if (end < 0)
    end = 0;
  if (start > (int64_t)blob->size)
    start = blob->size;
  if (end > (int64_t)blob->size)
    end = blob->size;
  if (start > end)
    start = end;

  // Create new blob with sliced data
  JSRT_Blob* new_blob = malloc(sizeof(JSRT_Blob));
  new_blob->size = end - start;
  new_blob->name = NULL;        // Sliced blob is a plain Blob, not a File
  new_blob->lastModified = 0;

  // Handle contentType option (third parameter)
  if (argc > 2 && JS_IsString(argv[2])) {
    const char* ct_str = JS_ToCString(ctx, argv[2]);
    if (ct_str) {
      new_blob->type = strdup(ct_str);
      JS_FreeCString(ctx, ct_str);
    } else {
      new_blob->type = strdup(blob->type);
    }
  } else {
    new_blob->type = strdup(blob->type);
  }

  if (new_blob->size > 0) {
    new_blob->data = malloc(new_blob->size);
    memcpy(new_blob->data, blob->data + start, new_blob->size);
  } else {
    new_blob->data = NULL;
  }

  JSValue new_obj = JS_NewObjectClass(ctx, JSRT_BlobClassID);
  JS_SetOpaque(new_obj, new_blob);
  return new_obj;
}

static JSValue JSRT_BlobText(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Blob* blob = JS_GetOpaque(this_val, JSRT_BlobClassID);
  if (!blob) {
    return JS_EXCEPTION;
  }

  /*
   * Create text content.
   *
   * JS_NewString() stops at the first NUL byte, so a blob containing
   * 0x00 was truncated ("A\0B" came back as "A"). JS_NewStringLen() takes
   * an explicit length and keeps every byte.
   */
  JSValue result;
  if (blob->data && blob->size > 0) {
    result = JS_NewStringLen(ctx, (const char*)blob->data, blob->size);
  } else {
    result = JS_NewString(ctx, "");
  }

  // Return a Promise that resolves with the text (per File API standard)
  JSValue resolving_funcs[2];
  JSValue promise = JS_NewPromiseCapability(ctx, resolving_funcs);
  if (!JS_IsException(promise)) {
    JS_Call(ctx, resolving_funcs[0], JS_UNDEFINED, 1, &result);
  }
  JS_FreeValue(ctx, result);
  JS_FreeValue(ctx, resolving_funcs[0]);
  JS_FreeValue(ctx, resolving_funcs[1]);
  return promise;
}

static JSValue JSRT_BlobArrayBuffer(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Blob* blob = JS_GetOpaque(this_val, JSRT_BlobClassID);
  if (!blob) {
    return JS_EXCEPTION;
  }

  // Create ArrayBuffer with a copy of the blob data (avoids use-after-free)
  JSValue arraybuffer = JS_NewArrayBufferCopy(ctx, blob->data, blob->size);

  // Return a Promise that resolves with the ArrayBuffer (per File API standard)
  JSValue resolving_funcs[2];
  JSValue promise = JS_NewPromiseCapability(ctx, resolving_funcs);
  if (!JS_IsException(promise)) {
    JS_Call(ctx, resolving_funcs[0], JS_UNDEFINED, 1, &arraybuffer);
  }
  JS_FreeValue(ctx, arraybuffer);
  JS_FreeValue(ctx, resolving_funcs[0]);
  JS_FreeValue(ctx, resolving_funcs[1]);
  return promise;
}

// Underlying source `start` callback for Blob.stream(). It reads the `_chunk`
// property stored on the source object (the Blob data as a Uint8Array),
// enqueues it into the controller, then closes the stream. This is the
// standard ReadableStream usage pattern.
static JSValue JSRT_BlobStreamStart(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_UNDEFINED;
  }
  JSValueConst controller = argv[0];

  JSValue chunk = JS_GetPropertyStr(ctx, this_val, "_chunk");
  if (!JS_IsUndefined(chunk) && !JS_IsNull(chunk)) {
    JSValue enqueue_fn = JS_GetPropertyStr(ctx, controller, "enqueue");
    JSValue enqueue_args[1] = {chunk};
    JSValue r = JS_Call(ctx, enqueue_fn, controller, 1, enqueue_args);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, enqueue_fn);
  }
  JS_FreeValue(ctx, chunk);

  JSValue close_fn = JS_GetPropertyStr(ctx, controller, "close");
  JSValue r = JS_Call(ctx, close_fn, controller, 0, NULL);
  JS_FreeValue(ctx, r);
  JS_FreeValue(ctx, close_fn);

  return JS_UNDEFINED;
}

static JSValue JSRT_BlobStream(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Blob* blob = JS_GetOpaque2(ctx, this_val, JSRT_BlobClassID);
  if (!blob) {
    return JS_EXCEPTION;
  }

  // Create a ReadableStream (requires Streams API, which is registered before
  // Blob during runtime setup). The underlying source enqueues a single
  // Uint8Array chunk containing the Blob data, then closes the stream.
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue readable_ctor = JS_GetPropertyStr(ctx, global, "ReadableStream");
  JS_FreeValue(ctx, global);
  if (JS_IsUndefined(readable_ctor) || JS_IsException(readable_ctor)) {
    JS_FreeValue(ctx, readable_ctor);
    return JS_ThrowReferenceError(ctx, "ReadableStream is not available");
  }

  // Build a Uint8Array chunk from a copy of the Blob data.
  JSValue arraybuffer = JS_NewArrayBufferCopy(ctx, blob->data, blob->size);
  if (JS_IsException(arraybuffer)) {
    JS_FreeValue(ctx, readable_ctor);
    return JS_EXCEPTION;
  }

  JSValue uint8_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "Uint8Array");
  JSValue chunk = JS_CallConstructor(ctx, uint8_ctor, 1, &arraybuffer);
  JS_FreeValue(ctx, uint8_ctor);
  JS_FreeValue(ctx, arraybuffer);
  if (JS_IsException(chunk)) {
    JS_FreeValue(ctx, readable_ctor);
    return JS_EXCEPTION;
  }

  // Create the underlying source object. The `start` C function reads the
  // `_chunk` property from `this` (the source), enqueues it, then closes the
  // controller. This mirrors the standard ReadableStream usage.
  JSValue source = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, source, "_chunk", chunk);  // ownership transferred to source
  JS_SetPropertyStr(ctx, source, "start",
                    JS_NewCFunction(ctx, JSRT_BlobStreamStart, "start", 1));

  JSValue stream = JS_CallConstructor(ctx, readable_ctor, 1, &source);
  JS_FreeValue(ctx, source);
  JS_FreeValue(ctx, readable_ctor);
  return stream;
}

// File implementation
//
// File extends Blob. It reuses JSRT_BlobClassID and the JSRT_Blob opaque struct
// (see the comment above JSRT_Blob) so all Blob accessors work on File
// instances. The File-ness is achieved through the prototype chain:
// File.prototype inherits from Blob.prototype and adds the `name` and
// `lastModified` getters.

static JSValue JSRT_FileConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  // new File(bits, name [, options])
  if (argc < 2 || JS_IsUndefined(argv[1])) {
    return JS_ThrowTypeError(ctx, "File constructor requires at least 2 arguments (bits, name)");
  }

  // Capture the name (argv[1]). Default to "" when missing.
  const char* name_str = JS_ToCString(ctx, argv[1]);
  if (!name_str) {
    return JS_EXCEPTION;
  }

  // Delegate the bits/options handling to the Blob constructor. The Blob
  // constructor reads the bits array (argv[0]) and the `type` option from
  // argv[1] (options). For File, options is argv[2]; pass it through directly
  // since the Blob constructor only looks at the `type` property and ignores
  // unknown keys like `lastModified`.
  JSValue blob_args[2];
  blob_args[0] = argc > 0 ? argv[0] : JS_UNDEFINED;
  blob_args[1] = argc > 2 ? argv[2] : JS_UNDEFINED;
  JSValue temp_blob = JSRT_BlobConstructor(ctx, new_target, 2, blob_args);
  if (JS_IsException(temp_blob)) {
    JS_FreeCString(ctx, name_str);
    return JS_EXCEPTION;
  }

  JSRT_Blob* blob = JS_GetOpaque(temp_blob, JSRT_BlobClassID);
  if (!blob) {
    JS_FreeValue(ctx, temp_blob);
    JS_FreeCString(ctx, name_str);
    return JS_ThrowTypeError(ctx, "Failed to create underlying Blob for File");
  }

  // Attach File-specific metadata.
  blob->name = strdup(name_str);
  JS_FreeCString(ctx, name_str);
  if (!blob->name) {
    JS_FreeValue(ctx, temp_blob);
    return JS_ThrowOutOfMemory(ctx);
  }

  // Parse lastModified from options; default to Date.now().
  blob->lastModified = 0;
  if (argc > 2 && JS_IsObject(argv[2])) {
    JSValue lm = JS_GetPropertyStr(ctx, argv[2], "lastModified");
    if (!JS_IsUndefined(lm)) {
      if (JS_ToInt64(ctx, &blob->lastModified, lm) != 0) {
        blob->lastModified = 0;
      }
    }
    JS_FreeValue(ctx, lm);
  }
  if (blob->lastModified == 0) {
    JSValue global_obj = JS_GetGlobalObject(ctx);
    JSValue date_ctor = JS_GetPropertyStr(ctx, global_obj, "Date");
    JSValue now_fn = JS_GetPropertyStr(ctx, date_ctor, "now");
    JSValue now_val = JS_Call(ctx, now_fn, date_ctor, 0, NULL);
    int64_t now_ms = 0;
    JS_ToInt64(ctx, &now_ms, now_val);
    blob->lastModified = now_ms;
    JS_FreeValue(ctx, now_val);
    JS_FreeValue(ctx, now_fn);
    JS_FreeValue(ctx, date_ctor);
    JS_FreeValue(ctx, global_obj);
  }

  // Create the File object using the same class ID as Blob so all Blob
  // accessors work transparently. Override the [[Prototype]] with
  // File.prototype (resolved through new_target) so the File getters are
  // exposed.
  JSValue obj = JS_NewObjectClass(ctx, JSRT_BlobClassID);
  if (JS_IsException(obj)) {
    JS_FreeValue(ctx, temp_blob);
    return JS_EXCEPTION;
  }

  JSValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
  if (JS_IsObject(proto)) {
    JS_SetPrototype(ctx, obj, proto);
  }
  JS_FreeValue(ctx, proto);

  // Transfer the opaque data to the File object and detach it from the
  // temporary Blob so its finalizer does not free the data.
  JS_SetOpaque(obj, blob);
  JS_SetOpaque(temp_blob, NULL);
  JS_FreeValue(ctx, temp_blob);

  return obj;
}

static JSValue JSRT_FileGetName(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Blob* blob = JS_GetOpaque2(ctx, this_val, JSRT_BlobClassID);
  if (!blob) {
    return JS_EXCEPTION;
  }
  return JS_NewString(ctx, blob->name ? blob->name : "");
}

static JSValue JSRT_FileGetLastModified(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Blob* blob = JS_GetOpaque2(ctx, this_val, JSRT_BlobClassID);
  if (!blob) {
    return JS_EXCEPTION;
  }
  return JS_NewInt64(ctx, blob->lastModified);
}

void JSRT_RuntimeSetupStdBlob(JSRT_Runtime* rt) {
  JSRT_Debug("JSRT_RuntimeSetupStdBlob: initializing Blob API");

  JSContext* ctx = rt->ctx;

  // Register Blob class
  JS_NewClassID(&JSRT_BlobClassID);
  JS_NewClass(rt->rt, JSRT_BlobClassID, &JSRT_BlobClass);

  JSValue blob_proto = JS_NewObject(ctx);

  // Properties
  JSValue get_size = JS_NewCFunction(ctx, JSRT_BlobGetSize, "get size", 0);
  JSValue get_type = JS_NewCFunction(ctx, JSRT_BlobGetType, "get type", 0);
  JSAtom size_atom = JS_NewAtom(ctx, "size");
  JSAtom type_atom = JS_NewAtom(ctx, "type");
  JS_DefinePropertyGetSet(ctx, blob_proto, size_atom, get_size, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, blob_proto, type_atom, get_type, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, size_atom);
  JS_FreeAtom(ctx, type_atom);

  // Methods
  JS_SetPropertyStr(ctx, blob_proto, "slice", JS_NewCFunction(ctx, JSRT_BlobSlice, "slice", 2));
  JS_SetPropertyStr(ctx, blob_proto, "text", JS_NewCFunction(ctx, JSRT_BlobText, "text", 0));
  JS_SetPropertyStr(ctx, blob_proto, "arrayBuffer", JS_NewCFunction(ctx, JSRT_BlobArrayBuffer, "arrayBuffer", 0));
  JS_SetPropertyStr(ctx, blob_proto, "stream", JS_NewCFunction(ctx, JSRT_BlobStream, "stream", 0));

  JS_SetClassProto(ctx, JSRT_BlobClassID, blob_proto);

  JSValue blob_ctor = JS_NewCFunction2(ctx, JSRT_BlobConstructor, "Blob", 2, JS_CFUNC_constructor, 0);
  // Connect Blob.prototype to the class prototype object so that
  // Object.getPrototypeOf(new Blob(...)) === Blob.prototype. This is also
  // required so that File.prototype can inherit from Blob.prototype.
  JS_DefinePropertyValueStr(ctx, blob_ctor, "prototype", JS_DupValue(ctx, blob_proto),
                            JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
  JS_DefinePropertyValueStr(ctx, blob_proto, "constructor", JS_DupValue(ctx, blob_ctor),
                            JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
  JS_SetPropertyStr(ctx, rt->global, "Blob", blob_ctor);

  // ===== File =====
  // File extends Blob. It reuses JSRT_BlobClassID (see JSRT_FileConstructor)
  // so File instances are transparently handled by every Blob accessor.
  // File.prototype inherits from Blob.prototype and adds the `name` and
  // `lastModified` getters.
  JSValue file_proto = JS_NewObject(ctx);
  // File.prototype.__proto__ === Blob.prototype
  JS_SetPrototype(ctx, file_proto, blob_proto);

  JSAtom file_name_atom = JS_NewAtom(ctx, "name");
  JSAtom file_last_modified_atom = JS_NewAtom(ctx, "lastModified");
  JS_DefinePropertyGetSet(ctx, file_proto, file_name_atom,
                          JS_NewCFunction(ctx, JSRT_FileGetName, "get name", 0), JS_UNDEFINED,
                          JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, file_proto, file_last_modified_atom,
                          JS_NewCFunction(ctx, JSRT_FileGetLastModified, "get lastModified", 0), JS_UNDEFINED,
                          JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, file_name_atom);
  JS_FreeAtom(ctx, file_last_modified_atom);

  JSValue file_ctor = JS_NewCFunction2(ctx, JSRT_FileConstructor, "File", 3, JS_CFUNC_constructor, 0);
  JS_DefinePropertyValueStr(ctx, file_ctor, "prototype", JS_DupValue(ctx, file_proto),
                            JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
  JS_DefinePropertyValueStr(ctx, file_proto, "constructor", JS_DupValue(ctx, file_ctor),
                            JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
  JS_SetPropertyStr(ctx, rt->global, "File", file_ctor);
}