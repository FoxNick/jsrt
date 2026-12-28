#include "clone.h"

#include <quickjs.h>
#include <quickjs-turbo.h>
#include <stdbool.h>
#include <stdint.h>

/* MessagePort transfer hooks implemented by the node worker_threads module.
 * Declared here (rather than including the node header) so the std clone
 * module stays decoupled from node internals. When the node module is not
 * linked these symbols are absent and no MessagePort is ever encountered. */
int jsrt_port_is_transferable(JSContext* ctx, JSValueConst value);
JSValue jsrt_port_transfer_same_thread(JSContext* ctx, JSValueConst port);
#include <stdlib.h>
#include <string.h>

#include "../util/debug.h"
#include "../util/list.h"

// Circular reference tracking. The old implementation was a singly-linked
// list with O(n) lookup, making structuredClone of a graph with n objects O(n^2).
// Use an open-addressing hash table keyed by the JSValue object pointer instead,
// so clone of large graphs is O(n). The table also keeps a linked list of all
// entries purely for O(1) teardown.
typedef struct JSRT_CloneEntry {
  JSValue original;
  JSValue clone;
  struct JSRT_CloneEntry* next;  // teardown list only
} JSRT_CloneEntry;

#define JSRT_CLONE_MAP_INIT_CAP 64u

typedef struct {
  JSRT_CloneEntry** buckets;  // open-addressing table (NULL = empty)
  uint32_t cap;               // always a power of two
  uint32_t count;
  JSRT_CloneEntry* all;       // teardown list
  // Builtin constructors cached for one structuredClone() call. Detecting
  // Map/Set/Date/RegExp/wrappers used to walk JS_GetGlobalObject + 7
  // JS_GetPropertyStr for EVERY visited value; resolve them once per call.
  JSValue ctor_boolean, ctor_number, ctor_string;  // wrappers have no brand API
} JSRT_CloneMap;

/* Mix a pointer into a bucket index. Pointers are typically aligned and share
 * high bits, so shift out low alignment bits before multiplying. */
static uint32_t jsrt_clone_map_hash(void* p, uint32_t mask) {
  uintptr_t x = (uintptr_t)p >> 3;
  x ^= x >> 16;
  x *= (uintptr_t)0x7feb352d;
  x ^= x >> 15;
  x *= (uintptr_t)0x846ca68b;
  x ^= x >> 16;
  return (uint32_t)x & mask;
}

static JSRT_CloneMap* JSRT_CloneMapNew() {
  JSRT_CloneMap* map = malloc(sizeof(JSRT_CloneMap));
  map->cap = JSRT_CLONE_MAP_INIT_CAP;
  map->buckets = (JSRT_CloneEntry**)calloc(map->cap, sizeof(JSRT_CloneEntry*));
  map->count = 0;
  map->all = NULL;
  map->ctor_boolean = map->ctor_number = map->ctor_string = JS_UNDEFINED;
  return map;
}

static void JSRT_CloneMapFree(JSContext* ctx, JSRT_CloneMap* map) {
  if (map) {
    JSRT_CloneEntry* entry = map->all;
    while (entry) {
      JSRT_CloneEntry* next = entry->next;
      JS_FreeValue(ctx, entry->original);
      JS_FreeValue(ctx, entry->clone);
      free(entry);
      entry = next;
    }
    free(map->buckets);
    JS_FreeValue(ctx, map->ctor_boolean);
    JS_FreeValue(ctx, map->ctor_number);
    JS_FreeValue(ctx, map->ctor_string);
    free(map);
  }
}

/* Grow the bucket array when load factor exceeds 0.75, rehashing all entries. */
static void jsrt_clone_map_grow(JSRT_CloneMap* map) {
  uint32_t new_cap = map->cap * 2;
  JSRT_CloneEntry** nb = (JSRT_CloneEntry**)calloc(new_cap, sizeof(JSRT_CloneEntry*));
  uint32_t mask = new_cap - 1;
  for (JSRT_CloneEntry* e = map->all; e; e = e->next) {
    uint32_t i = jsrt_clone_map_hash(JS_VALUE_GET_PTR(e->original), mask);
    while (nb[i]) i = (i + 1) & mask;
    nb[i] = e;
  }
  free(map->buckets);
  map->buckets = nb;
  map->cap = new_cap;
}

static JSValue JSRT_CloneMapGet(JSRT_CloneMap* map, JSContext* ctx, JSValue original) {
  void* key = JS_VALUE_GET_PTR(original);
  uint32_t mask = map->cap - 1;
  uint32_t i = jsrt_clone_map_hash(key, mask);
  while (map->buckets[i]) {
    JSRT_CloneEntry* e = map->buckets[i];
    if (JS_VALUE_GET_PTR(e->original) == key) return JS_DupValue(ctx, e->clone);
    i = (i + 1) & mask;
  }
  return JS_UNDEFINED;
}

static void JSRT_CloneMapSet(JSRT_CloneMap* map, JSContext* ctx, JSValue original, JSValue clone) {
  if ((map->count + 1) * 4 > map->cap * 3) jsrt_clone_map_grow(map);
  JSRT_CloneEntry* entry = malloc(sizeof(JSRT_CloneEntry));
  entry->original = JS_DupValue(ctx, original);
  entry->clone = JS_DupValue(ctx, clone);
  entry->next = map->all;
  map->all = entry;
  void* key = JS_VALUE_GET_PTR(original);
  uint32_t mask = map->cap - 1;
  uint32_t i = jsrt_clone_map_hash(key, mask);
  while (map->buckets[i]) i = (i + 1) & mask;
  map->buckets[i] = entry;
  map->count++;
}

// Clear any pending exception stored in the context. Used after a probing
// API call (e.g. JS_GetTypedArrayBuffer / JS_GetArrayBuffer) that throws when
// the value is not of the expected type.
static void JSRT_ClearPendingException(JSContext* ctx) {
  JSValue exc = JS_GetException(ctx);
  JS_FreeValue(ctx, exc);
}

// Returns 1 if `value` is an instance of the global constructor named
// `ctor_name`, 0 otherwise. Any exception raised during the check is cleared
// and treated as "not an instance".
static int JSRT_IsInstanceOfCtor(JSContext* ctx, JSValueConst value, JSValueConst ctor) {
  if (JS_IsUndefined(ctor) || JS_IsNull(ctor))
    return 0;
  int result = JS_IsInstanceOf(ctx, value, ctor);
  if (result < 0) {
    JSRT_ClearPendingException(ctx);
    return 0;
  }
  return result;
}

// Resolve the builtin constructors once per structuredClone() call, so the
// recursive type-detection path does not repeat 7 global property lookups
// for every value it visits.
static void JSRT_CloneCacheConstructors(JSContext* ctx, JSRT_CloneMap* map) {
  JSValue global = JS_GetGlobalObject(ctx);
  map->ctor_boolean = JS_GetPropertyStr(ctx, global, "Boolean");
  map->ctor_number  = JS_GetPropertyStr(ctx, global, "Number");
  map->ctor_string  = JS_GetPropertyStr(ctx, global, "String");
  JS_FreeValue(ctx, global);
}

// Forward declaration
static JSValue JSRT_CloneValueInternal(JSContext* ctx, JSValue value, JSRT_CloneMap* map);

static JSValue JSRT_CloneArray(JSContext* ctx, JSValue array, JSRT_CloneMap* map) {
  JSValue length_val = JS_GetPropertyStr(ctx, array, "length");
  if (JS_IsException(length_val)) {
    return JS_EXCEPTION;
  }

  uint32_t length;
  if (JS_ToUint32(ctx, &length, length_val)) {
    JS_FreeValue(ctx, length_val);
    return JS_EXCEPTION;
  }
  JS_FreeValue(ctx, length_val);

  JSValue cloned_array = JS_NewArray(ctx);
  if (JS_IsException(cloned_array)) {
    return JS_EXCEPTION;
  }

  // Add to map before cloning elements to handle circular references
  JSRT_CloneMapSet(map, ctx, array, cloned_array);

  for (uint32_t i = 0; i < length; i++) {
    JSValue element = JS_GetPropertyUint32(ctx, array, i);
    if (JS_IsException(element)) {
      JS_FreeValue(ctx, cloned_array);
      return JS_EXCEPTION;
    }

    JSValue cloned_element = JSRT_CloneValueInternal(ctx, element, map);
    JS_FreeValue(ctx, element);

    if (JS_IsException(cloned_element)) {
      JS_FreeValue(ctx, cloned_array);
      return JS_EXCEPTION;
    }

    if (JS_SetPropertyUint32(ctx, cloned_array, i, cloned_element) < 0) {
      JS_FreeValue(ctx, cloned_element);
      JS_FreeValue(ctx, cloned_array);
      return JS_EXCEPTION;
    }
  }

  return cloned_array;
}

static JSValue JSRT_CloneObject(JSContext* ctx, JSValue object, JSRT_CloneMap* map) {
  JSValue cloned_object = JS_NewObject(ctx);
  if (JS_IsException(cloned_object)) {
    return JS_EXCEPTION;
  }

  // Add to map before cloning properties to handle circular references
  JSRT_CloneMapSet(map, ctx, object, cloned_object);

  // Get property names
  JSPropertyEnum* props = NULL;
  uint32_t prop_count = 0;

  if (JS_GetOwnPropertyNames(ctx, &props, &prop_count, object,
                             JS_GPN_STRING_MASK | JS_GPN_SYMBOL_MASK | JS_GPN_ENUM_ONLY) < 0) {
    JS_FreeValue(ctx, cloned_object);
    return JS_EXCEPTION;
  }

  for (uint32_t i = 0; i < prop_count; i++) {
    JSAtom prop_atom = props[i].atom;
    JSValue prop_value = JS_GetProperty(ctx, object, prop_atom);

    if (JS_IsException(prop_value)) {
      JS_FreeValue(ctx, cloned_object);
      js_free(ctx, props);
      return JS_EXCEPTION;
    }

    JSValue cloned_value = JSRT_CloneValueInternal(ctx, prop_value, map);
    JS_FreeValue(ctx, prop_value);

    if (JS_IsException(cloned_value)) {
      JS_FreeValue(ctx, cloned_object);
      js_free(ctx, props);
      return JS_EXCEPTION;
    }

    if (JS_SetProperty(ctx, cloned_object, prop_atom, cloned_value) < 0) {
      JS_FreeValue(ctx, cloned_value);
      JS_FreeValue(ctx, cloned_object);
      js_free(ctx, props);
      return JS_EXCEPTION;
    }
  }

  js_free(ctx, props);
  return cloned_object;
}

static JSValue JSRT_CloneDate(JSContext* ctx, JSValue date) {
  // 直接读取 [[DateValue]] 内部槽并用引擎原生构造器创建 Date：
  // 相比 getTime()+全局 Date 构造，省两次属性查找/两次 JS 调用，且不受
  // 用户 monkey-patch Date.prototype.getTime / 全局 Date 影响，符合
  // structuredClone 的 Date 语义（Node 标准）。
  double epoch_ms;
  if (QJS_GetDateValue(ctx, date, &epoch_ms) < 0) {
    return JS_EXCEPTION;
  }
  return JS_NewDate(ctx, epoch_ms);
}

static JSValue JSRT_CloneRegExp(JSContext* ctx, JSValue regexp) {
  // Get source and flags
  JSValue source = JS_GetPropertyStr(ctx, regexp, "source");
  JSValue flags = JS_GetPropertyStr(ctx, regexp, "flags");

  if (JS_IsException(source) || JS_IsException(flags)) {
    JS_FreeValue(ctx, source);
    JS_FreeValue(ctx, flags);
    return JS_EXCEPTION;
  }

  // Create new RegExp
  JSValue regexp_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "RegExp");
  JSValue args[2] = {source, flags};
  JSValue cloned_regexp = JS_CallConstructor(ctx, regexp_ctor, 2, args);

  JS_FreeValue(ctx, regexp_ctor);
  JS_FreeValue(ctx, source);
  JS_FreeValue(ctx, flags);

  return cloned_regexp;
}

// Clone a TypedArray. `buffer` is the underlying ArrayBuffer already obtained
// from JS_GetTypedArrayBuffer (the caller keeps ownership and frees it).
// Only the viewed portion [byte_offset, byte_offset + byte_length) is copied.
static JSValue JSRT_CloneTypedArray(JSContext* ctx, JSValue value, JSRT_CloneMap* map,
                                    JSValueConst buffer, size_t byte_offset,
                                    size_t byte_length) {
  size_t buffer_size = 0;
  uint8_t* buffer_data = JS_GetArrayBuffer(ctx, &buffer_size, buffer);
  if (!buffer_data) {
    return JS_EXCEPTION;
  }

  // Copy just the viewed portion into a fresh ArrayBuffer.
  JSValue new_buffer =
      JS_NewArrayBufferCopy(ctx, buffer_data + byte_offset, byte_length);
  if (JS_IsException(new_buffer)) {
    return JS_EXCEPTION;
  }

  // Construct a new typed array of the same type using its constructor.
  JSValue ctor = JS_GetPropertyStr(ctx, value, "constructor");
  if (JS_IsException(ctor)) {
    JS_FreeValue(ctx, new_buffer);
    return JS_EXCEPTION;
  }

  JSValue cloned = JS_CallConstructor(ctx, ctor, 1, &new_buffer);
  JS_FreeValue(ctx, ctor);
  JS_FreeValue(ctx, new_buffer);
  if (JS_IsException(cloned)) {
    return JS_EXCEPTION;
  }

  JSRT_CloneMapSet(map, ctx, value, cloned);
  return cloned;
}

/*
 * Clone a DataView.
 *
 * The structured clone algorithm keeps the DataView type and its view window
 * over the cloned buffer. Without an explicit branch a DataView fell through
 * to the plain-object path, so structuredClone(dv) returned a bare {} - the
 * buffer, the byte offset, the length and every byte were lost.
 */
static JSValue JSRT_CloneDataView(JSContext* ctx, JSValue value, JSRT_CloneMap* map) {
  size_t byte_offset = 0;
  size_t byte_length = 0;
  JSValue buffer = JS_GetDataViewBuffer(ctx, value, &byte_offset, &byte_length, NULL);
  if (JS_IsException(buffer)) {
    return JS_EXCEPTION;
  }

  size_t buffer_size = 0;
  uint8_t* buffer_data = JS_GetArrayBuffer(ctx, &buffer_size, buffer);
  if (!buffer_data) {
    JS_FreeValue(ctx, buffer);
    return JS_EXCEPTION;
  }

  // Copy the viewed window into a fresh buffer and build a DataView over it.
  JSValue new_buffer =
      JS_NewArrayBufferCopy(ctx, buffer_data + byte_offset, byte_length);
  JS_FreeValue(ctx, buffer);
  if (JS_IsException(new_buffer)) {
    return JS_EXCEPTION;
  }

  JSValue global = JS_GetGlobalObject(ctx);
  JSValue ctor = JS_GetPropertyStr(ctx, global, "DataView");
  JS_FreeValue(ctx, global);
  if (JS_IsException(ctor)) {
    JS_FreeValue(ctx, new_buffer);
    return JS_EXCEPTION;
  }

  JSValue cloned = JS_CallConstructor(ctx, ctor, 1, &new_buffer);
  JS_FreeValue(ctx, ctor);
  JS_FreeValue(ctx, new_buffer);
  if (JS_IsException(cloned)) {
    return JS_EXCEPTION;
  }

  JSRT_CloneMapSet(map, ctx, value, cloned);
  return cloned;
}

// Clone an ArrayBuffer. `data`/`size` are the raw bytes already obtained from
// JS_GetArrayBuffer.
static JSValue JSRT_CloneArrayBuffer(JSContext* ctx, JSValue value, JSRT_CloneMap* map,
                                     const uint8_t* data, size_t size) {
  JSValue cloned = JS_NewArrayBufferCopy(ctx, data, size);
  if (JS_IsException(cloned)) {
    return JS_EXCEPTION;
  }

  JSRT_CloneMapSet(map, ctx, value, cloned);
  return cloned;
}

// Clone a Map by iterating its entries and recursively cloning keys/values.
// (Named JSRT_CloneMapValue to avoid clashing with the JSRT_CloneMap struct
//  used for circular-reference tracking.)
static JSValue JSRT_CloneMapValue(JSContext* ctx, JSValue value, JSRT_CloneMap* map) {
  JSValue global = JS_UNDEFINED;
  JSValue map_ctor = JS_UNDEFINED;
  JSValue cloned = JS_UNDEFINED;
  JSValue set_method = JS_UNDEFINED;
  JSValue entries_method = JS_UNDEFINED;
  JSValue iterator = JS_UNDEFINED;
  JSValue next_method = JS_UNDEFINED;
  JSValue next_result = JS_UNDEFINED;
  JSValue done_val = JS_UNDEFINED;
  JSValue entry = JS_UNDEFINED;
  JSValue key = JS_UNDEFINED;
  JSValue val = JS_UNDEFINED;
  JSValue cloned_key = JS_UNDEFINED;
  JSValue cloned_val = JS_UNDEFINED;
  JSValue set_result = JS_UNDEFINED;
  JSValue ret = JS_UNDEFINED;

  global = JS_GetGlobalObject(ctx);
  map_ctor = JS_GetPropertyStr(ctx, global, "Map");
  if (JS_IsException(map_ctor)) {
    goto fail;
  }

  cloned = JS_CallConstructor(ctx, map_ctor, 0, NULL);
  if (JS_IsException(cloned)) {
    goto fail;
  }

  // Register the clone before recursing so circular references are preserved.
  JSRT_CloneMapSet(map, ctx, value, cloned);

  set_method = JS_GetPropertyStr(ctx, cloned, "set");
  if (JS_IsException(set_method)) {
    goto fail;
  }

  entries_method = JS_GetPropertyStr(ctx, value, "entries");
  if (JS_IsException(entries_method)) {
    goto fail;
  }

  iterator = JS_Call(ctx, entries_method, value, 0, NULL);
  if (JS_IsException(iterator)) {
    goto fail;
  }

  while (1) {
    next_method = JS_GetPropertyStr(ctx, iterator, "next");
    if (JS_IsException(next_method)) {
      goto fail;
    }

    next_result = JS_Call(ctx, next_method, iterator, 0, NULL);
    JS_FreeValue(ctx, next_method);
    next_method = JS_UNDEFINED;
    if (JS_IsException(next_result)) {
      goto fail;
    }

    done_val = JS_GetPropertyStr(ctx, next_result, "done");
    if (JS_IsException(done_val)) {
      goto fail;
    }

    int done = JS_ToBool(ctx, done_val);
    JS_FreeValue(ctx, done_val);
    done_val = JS_UNDEFINED;
    if (done < 0) {
      goto fail;
    }
    if (done) {
      JS_FreeValue(ctx, next_result);
      next_result = JS_UNDEFINED;
      break;
    }

    entry = JS_GetPropertyStr(ctx, next_result, "value");
    JS_FreeValue(ctx, next_result);
    next_result = JS_UNDEFINED;
    if (JS_IsException(entry)) {
      goto fail;
    }

    key = JS_GetPropertyUint32(ctx, entry, 0);
    val = JS_GetPropertyUint32(ctx, entry, 1);
    JS_FreeValue(ctx, entry);
    entry = JS_UNDEFINED;
    if (JS_IsException(key) || JS_IsException(val)) {
      goto fail;
    }

    cloned_key = JSRT_CloneValueInternal(ctx, key, map);
    JS_FreeValue(ctx, key);
    key = JS_UNDEFINED;
    if (JS_IsException(cloned_key)) {
      goto fail;
    }

    cloned_val = JSRT_CloneValueInternal(ctx, val, map);
    JS_FreeValue(ctx, val);
    val = JS_UNDEFINED;
    if (JS_IsException(cloned_val)) {
      goto fail;
    }

    {
      JSValue args[2] = {cloned_key, cloned_val};
      set_result = JS_Call(ctx, set_method, cloned, 2, args);
    }
    JS_FreeValue(ctx, cloned_key);
    cloned_key = JS_UNDEFINED;
    JS_FreeValue(ctx, cloned_val);
    cloned_val = JS_UNDEFINED;
    if (JS_IsException(set_result)) {
      goto fail;
    }
    JS_FreeValue(ctx, set_result);
    set_result = JS_UNDEFINED;
  }

  ret = JS_DupValue(ctx, cloned);
  goto cleanup;

fail:
  ret = JS_EXCEPTION;

cleanup:
  JS_FreeValue(ctx, set_result);
  JS_FreeValue(ctx, cloned_val);
  JS_FreeValue(ctx, cloned_key);
  JS_FreeValue(ctx, val);
  JS_FreeValue(ctx, key);
  JS_FreeValue(ctx, entry);
  JS_FreeValue(ctx, done_val);
  JS_FreeValue(ctx, next_result);
  JS_FreeValue(ctx, next_method);
  JS_FreeValue(ctx, iterator);
  JS_FreeValue(ctx, entries_method);
  JS_FreeValue(ctx, set_method);
  JS_FreeValue(ctx, cloned);
  JS_FreeValue(ctx, map_ctor);
  JS_FreeValue(ctx, global);
  return ret;
}

// Clone a Set by iterating its values and recursively cloning each one.
static JSValue JSRT_CloneSetValue(JSContext* ctx, JSValue value, JSRT_CloneMap* map) {
  JSValue global = JS_UNDEFINED;
  JSValue set_ctor = JS_UNDEFINED;
  JSValue cloned = JS_UNDEFINED;
  JSValue add_method = JS_UNDEFINED;
  JSValue values_method = JS_UNDEFINED;
  JSValue iterator = JS_UNDEFINED;
  JSValue next_method = JS_UNDEFINED;
  JSValue next_result = JS_UNDEFINED;
  JSValue done_val = JS_UNDEFINED;
  JSValue item = JS_UNDEFINED;
  JSValue cloned_item = JS_UNDEFINED;
  JSValue add_result = JS_UNDEFINED;
  JSValue ret = JS_UNDEFINED;

  global = JS_GetGlobalObject(ctx);
  set_ctor = JS_GetPropertyStr(ctx, global, "Set");
  if (JS_IsException(set_ctor)) {
    goto fail;
  }

  cloned = JS_CallConstructor(ctx, set_ctor, 0, NULL);
  if (JS_IsException(cloned)) {
    goto fail;
  }

  // Register the clone before recursing so circular references are preserved.
  JSRT_CloneMapSet(map, ctx, value, cloned);

  add_method = JS_GetPropertyStr(ctx, cloned, "add");
  if (JS_IsException(add_method)) {
    goto fail;
  }

  values_method = JS_GetPropertyStr(ctx, value, "values");
  if (JS_IsException(values_method)) {
    goto fail;
  }

  iterator = JS_Call(ctx, values_method, value, 0, NULL);
  if (JS_IsException(iterator)) {
    goto fail;
  }

  while (1) {
    next_method = JS_GetPropertyStr(ctx, iterator, "next");
    if (JS_IsException(next_method)) {
      goto fail;
    }

    next_result = JS_Call(ctx, next_method, iterator, 0, NULL);
    JS_FreeValue(ctx, next_method);
    next_method = JS_UNDEFINED;
    if (JS_IsException(next_result)) {
      goto fail;
    }

    done_val = JS_GetPropertyStr(ctx, next_result, "done");
    if (JS_IsException(done_val)) {
      goto fail;
    }

    int done = JS_ToBool(ctx, done_val);
    JS_FreeValue(ctx, done_val);
    done_val = JS_UNDEFINED;
    if (done < 0) {
      goto fail;
    }
    if (done) {
      JS_FreeValue(ctx, next_result);
      next_result = JS_UNDEFINED;
      break;
    }

    item = JS_GetPropertyStr(ctx, next_result, "value");
    JS_FreeValue(ctx, next_result);
    next_result = JS_UNDEFINED;
    if (JS_IsException(item)) {
      goto fail;
    }

    cloned_item = JSRT_CloneValueInternal(ctx, item, map);
    JS_FreeValue(ctx, item);
    item = JS_UNDEFINED;
    if (JS_IsException(cloned_item)) {
      goto fail;
    }

    add_result = JS_Call(ctx, add_method, cloned, 1, &cloned_item);
    JS_FreeValue(ctx, cloned_item);
    cloned_item = JS_UNDEFINED;
    if (JS_IsException(add_result)) {
      goto fail;
    }
    JS_FreeValue(ctx, add_result);
    add_result = JS_UNDEFINED;
  }

  ret = JS_DupValue(ctx, cloned);
  goto cleanup;

fail:
  ret = JS_EXCEPTION;

cleanup:
  JS_FreeValue(ctx, add_result);
  JS_FreeValue(ctx, cloned_item);
  JS_FreeValue(ctx, item);
  JS_FreeValue(ctx, done_val);
  JS_FreeValue(ctx, next_result);
  JS_FreeValue(ctx, next_method);
  JS_FreeValue(ctx, iterator);
  JS_FreeValue(ctx, values_method);
  JS_FreeValue(ctx, add_method);
  JS_FreeValue(ctx, cloned);
  JS_FreeValue(ctx, set_ctor);
  JS_FreeValue(ctx, global);
  return ret;
}

// Clone an Error (or subclass) by creating a new instance of the same
// constructor and copying the `message` property. The ES2022 `cause` property
// and any other enumerable own properties are deep-cloned as well, so that the
// structured clone semantics match the HTML spec (which copies all own
// properties of Error objects).
static JSValue JSRT_CloneError(JSContext* ctx, JSValue value, JSRT_CloneMap* map) {
  JSValue ctor = JS_GetPropertyStr(ctx, value, "constructor");
  if (JS_IsException(ctor)) {
    return JS_EXCEPTION;
  }

  JSValue message = JS_GetPropertyStr(ctx, value, "message");
  if (JS_IsException(message)) {
    JS_FreeValue(ctx, ctor);
    return JS_EXCEPTION;
  }

  JSValue cloned = JS_CallConstructor(ctx, ctor, 1, &message);
  JS_FreeValue(ctx, message);
  JS_FreeValue(ctx, ctor);
  if (JS_IsException(cloned)) {
    return JS_EXCEPTION;
  }

  JSRT_CloneMapSet(map, ctx, value, cloned);

  // The ES2022 `cause` property is non-enumerable on Error instances (matching
  // browser behaviour), so it is not picked up by the enumerable-own-property
  // loop below. Handle it explicitly and deep-clone its value so that nested
  // error chains survive structuredClone.
  JSValue cause = JS_GetPropertyStr(ctx, value, "cause");
  if (!JS_IsException(cause) && !JS_IsUndefined(cause)) {
    JSValue cloned_cause = JSRT_CloneValueInternal(ctx, cause, map);
    JS_FreeValue(ctx, cause);
    if (!JS_IsException(cloned_cause)) {
      // Use JS_SetPropertyStr so the property is created even though
      // `cause` is normally non-enumerable; the standard requires it to be
      // present on the clone with the same value.
      if (JS_SetPropertyStr(ctx, cloned, "cause", cloned_cause) < 0) {
        JS_FreeValue(ctx, cloned_cause);
        JSRT_ClearPendingException(ctx);
      }
    } else {
      JSRT_ClearPendingException(ctx);
    }
  } else {
    JS_FreeValue(ctx, cause);
    JSRT_ClearPendingException(ctx);
  }

  // Copy all enumerable own properties (e.g. `stack`, `code`, user-defined
  // fields, ...). `message` is set by the constructor and `cause` is handled
  // above, so skip those to avoid clobbering them.
  JSPropertyEnum* props = NULL;
  uint32_t prop_count = 0;
  if (JS_GetOwnPropertyNames(ctx, &props, &prop_count, value,
                             JS_GPN_STRING_MASK | JS_GPN_SYMBOL_MASK | JS_GPN_ENUM_ONLY) >= 0) {
    for (uint32_t i = 0; i < prop_count; i++) {
      JSAtom prop_atom = props[i].atom;
      // Skip `message` (already handled by the constructor) and `cause`
      // (handled explicitly above) to avoid clobbering them.
      const char* name = JS_AtomToCString(ctx, prop_atom);
      if (name && (strcmp(name, "message") == 0 || strcmp(name, "cause") == 0)) {
        JS_FreeCString(ctx, name);
        continue;
      }
      if (name) {
        JS_FreeCString(ctx, name);
      }

      JSValue prop_value = JS_GetProperty(ctx, value, prop_atom);
      if (JS_IsException(prop_value)) {
        JSRT_ClearPendingException(ctx);
        continue;
      }

      JSValue cloned_value = JSRT_CloneValueInternal(ctx, prop_value, map);
      JS_FreeValue(ctx, prop_value);
      if (JS_IsException(cloned_value)) {
        JSRT_ClearPendingException(ctx);
        continue;
      }

      if (JS_SetProperty(ctx, cloned, prop_atom, cloned_value) < 0) {
        JS_FreeValue(ctx, cloned_value);
        JSRT_ClearPendingException(ctx);
      }
    }
    js_free(ctx, props);
  }

  return cloned;
}

// Free callback for ArrayBuffers created by the transfer machinery. The data
// buffer is malloc'd by us, so plain free() is the right deallocator.
static void JSRT_TransferArrayBufferFree(JSRuntime* rt, void* opaque, void* ptr) {
  (void)rt;
  (void)opaque;
  free(ptr);
}

// Walk the `transfer` option array and, for every ArrayBuffer it contains,
// build a transferred clone (a new ArrayBuffer owning a private copy of the
// bytes) and register it in `map` so the cloning algorithm reuses it instead
// of copying the original again. Returns a freshly allocated linked list of
// the original ArrayBuffers that must be detached after cloning, or NULL on
// failure. The caller frees the list (but not the contained JSValues, which
// are dup'd by the caller's transfer_list ownership).
typedef struct JSRT_TransferNode {
  JSValue original;
  bool is_port;  /* MessagePort: already detached by the transfer hook */
  struct JSRT_TransferNode* next;
} JSRT_TransferNode;

static JSRT_TransferNode* JSRT_BuildTransferMap(JSContext* ctx, JSValueConst transfer_list,
                                                JSRT_CloneMap* map) {
  JSRT_TransferNode* head = NULL;
  int is_arr = JS_IsArray(ctx, transfer_list);
  if (is_arr <= 0) {
    if (is_arr < 0) {
      JSRT_ClearPendingException(ctx);
    }
    return NULL;
  }

  JSValue length_val = JS_GetPropertyStr(ctx, transfer_list, "length");
  if (JS_IsException(length_val)) {
    JSRT_ClearPendingException(ctx);
    return NULL;
  }
  uint32_t length = 0;
  if (JS_ToUint32(ctx, &length, length_val) < 0) {
    JSRT_ClearPendingException(ctx);
    length = 0;
  }
  JS_FreeValue(ctx, length_val);

  for (uint32_t i = 0; i < length; i++) {
    JSValue item = JS_GetPropertyUint32(ctx, transfer_list, i);
    if (JS_IsException(item)) {
      JSRT_ClearPendingException(ctx);
      continue;
    }

    // MessagePorts are transferable: the worker_threads hook creates a fresh
    // wrapper bound to the same mailbox and detaches the original. Register the
    // new wrapper in the clone map so references to this port inside `value`
    // resolve to it (matching ArrayBuffer transfer symmetry).
    if (jsrt_port_is_transferable(ctx, item)) {
      JSValue existing = JSRT_CloneMapGet(map, ctx, item);
      if (!JS_IsUndefined(existing)) {
        JS_FreeValue(ctx, existing);
        JS_FreeValue(ctx, item);
        continue;
      }
      JSValue new_port = jsrt_port_transfer_same_thread(ctx, item);
      if (JS_IsException(new_port)) {
        JSRT_ClearPendingException(ctx);
        JS_FreeValue(ctx, item);
        continue;
      }
      JSRT_CloneMapSet(map, ctx, item, new_port);
      JS_FreeValue(ctx, new_port);  // map keeps a reference
      JSRT_TransferNode* node = malloc(sizeof(JSRT_TransferNode));
      if (node) {
        node->original = JS_DupValue(ctx, item);
        node->is_port = true;
        node->next = head;
        head = node;
      }
      JS_FreeValue(ctx, item);
      continue;
    }

    // ArrayBuffers are transferred by copying bytes into a private buffer.
    size_t size = 0;
    uint8_t* data = JS_GetArrayBuffer(ctx, &size, item);
    if (!data) {
      JSRT_ClearPendingException(ctx);
      JS_FreeValue(ctx, item);
      continue;
    }

    // If this ArrayBuffer was already registered (duplicate in transfer list),
    // skip it to avoid leaking a second clone.
    JSValue existing = JSRT_CloneMapGet(map, ctx, item);
    if (!JS_IsUndefined(existing)) {
      JS_FreeValue(ctx, existing);
      JS_FreeValue(ctx, item);
      continue;
    }

    // Allocate a private copy of the bytes and wrap it in a new ArrayBuffer
    // owned by us. This is what the clone will reference.
    uint8_t* new_data = NULL;
    if (size > 0) {
      new_data = malloc(size);
      if (!new_data) {
        JS_FreeValue(ctx, item);
        continue;
      }
      memcpy(new_data, data, size);
    }
    JSValue new_buffer =
        JS_NewArrayBuffer(ctx, new_data, size, JSRT_TransferArrayBufferFree, NULL, 0);
    if (JS_IsException(new_buffer)) {
      free(new_data);
      JSRT_ClearPendingException(ctx);
      JS_FreeValue(ctx, item);
      continue;
    }

    // Register the transfer mapping so that when the cloning algorithm
    // encounters the original ArrayBuffer inside `value`, it returns this
    // pre-built clone instead of copying the bytes again.
    JSRT_CloneMapSet(map, ctx, item, new_buffer);
    JS_FreeValue(ctx, new_buffer);  // map keeps a reference

    // Remember the original so we can detach it once cloning is done.
    JSRT_TransferNode* node = malloc(sizeof(JSRT_TransferNode));
    if (node) {
      node->original = JS_DupValue(ctx, item);
      node->is_port = false;
      node->next = head;
      head = node;
    }

    JS_FreeValue(ctx, item);
  }

  return head;
}

static void JSRT_DetachTransferList(JSContext* ctx, JSRT_TransferNode* head) {
  JSRT_TransferNode* node = head;
  while (node) {
    JSRT_TransferNode* next = node->next;
    // MessagePorts were already detached inside the transfer hook (same-runtime
    // transfer keeps the mailbox alive); only ArrayBuffers need detaching here.
    if (!node->is_port) {
      // Detach is a no-op (and safe) if the buffer was already detached by a
      // previous entry pointing at the same ArrayBuffer.
      JS_DetachArrayBuffer(ctx, node->original);
    }
    JS_FreeValue(ctx, node->original);
    free(node);
    node = next;
  }
}

// Clone a Boolean/Number/String wrapper object by extracting its primitive
// value (via valueOf) and constructing a new wrapper of the same type.
static JSValue JSRT_CloneWrapper(JSContext* ctx, JSValue value, JSRT_CloneMap* map) {
  JSValue ctor = JS_GetPropertyStr(ctx, value, "constructor");
  if (JS_IsException(ctor)) {
    return JS_EXCEPTION;
  }

  JSValue value_of = JS_GetPropertyStr(ctx, value, "valueOf");
  if (JS_IsException(value_of)) {
    JS_FreeValue(ctx, ctor);
    return JS_EXCEPTION;
  }

  JSValue primitive = JS_Call(ctx, value_of, value, 0, NULL);
  JS_FreeValue(ctx, value_of);
  if (JS_IsException(primitive)) {
    JS_FreeValue(ctx, ctor);
    return JS_EXCEPTION;
  }

  JSValue cloned = JS_CallConstructor(ctx, ctor, 1, &primitive);
  JS_FreeValue(ctx, primitive);
  JS_FreeValue(ctx, ctor);
  if (JS_IsException(cloned)) {
    return JS_EXCEPTION;
  }

  JSRT_CloneMapSet(map, ctx, value, cloned);
  return cloned;
}

static JSValue JSRT_CloneValueInternal(JSContext* ctx, JSValue value, JSRT_CloneMap* map) {
  uint32_t tag = JS_VALUE_GET_NORM_TAG(value);

  // Primitives can never participate in a cycle — duplicate them directly
  // WITHOUT scanning the CloneMap. Previously every value (including the
  // dozens of primitive fields in a wide object) paid an O(n) linked-list
  // walk before reaching this switch.
  switch (tag) {
    case JS_TAG_NULL:
    case JS_TAG_UNDEFINED:
    case JS_TAG_BOOL:
    case JS_TAG_INT:
    case JS_TAG_FLOAT64:
    case JS_TAG_STRING:
      return JS_DupValue(ctx, value);

    case JS_TAG_OBJECT: {
      // Only objects can be cyclic — check the map here, not above.
      JSValue existing = JSRT_CloneMapGet(map, ctx, value);
      if (!JS_IsUndefined(existing)) {
        return existing;
      }

      // 1. Array (reliable class check via the public API)
      int is_array = JS_IsArray(ctx, value);
      if (is_array > 0) {
        return JSRT_CloneArray(ctx, value, map);
      }
      if (is_array < 0) {
        JSRT_ClearPendingException(ctx);
      }

      // 2. Error and its subclasses (JS_IsError checks the internal class id,
      //    which is shared by all Error subclasses such as TypeError, etc.)
      if (JS_IsError(ctx, value)) {
        return JSRT_CloneError(ctx, value, map);
      }

      // 3. TypedArray — guard with the engine's O(1) brand predicate first.
      //    JS_GetTypedArrayBuffer() throws a TypeError for non-typed-arrays;
      //    probing with every plain object paid exception construction+clear.
      //    JS_GetTypedArrayType() >= 0 is the same class-id check the engine
      //    uses internally, with no exception side effects.
      if (JS_GetTypedArrayType(value) >= 0) {
        size_t byte_offset = 0;
        size_t byte_length = 0;
        size_t bytes_per_element = 0;
        JSValue buffer =
            JS_GetTypedArrayBuffer(ctx, value, &byte_offset, &byte_length, &bytes_per_element);
        if (!JS_IsException(buffer)) {
          JSValue result =
              JSRT_CloneTypedArray(ctx, value, map, buffer, byte_offset, byte_length);
          JS_FreeValue(ctx, buffer);
          return result;
        }
        JS_FreeValue(ctx, buffer);  // free JS_EXCEPTION (no-op)
        JSRT_ClearPendingException(ctx);
      }

      // 4. DataView — must be handled before the plain-object fallback,
      //    otherwise the clone loses its type and contents entirely.
      if (JS_IsDataView(value)) {
        return JSRT_CloneDataView(ctx, value, map);
      }

      // 5. ArrayBuffer — guard with JS_IsArrayBuffer (matches SAB too), avoiding
      //    the wrong-type TypeError that JS_GetArrayBuffer raises otherwise.
      if (JS_IsArrayBuffer(value)) {
        size_t size = 0;
        uint8_t* data = JS_GetArrayBuffer(ctx, &size, value);
        if (data) {
          return JSRT_CloneArrayBuffer(ctx, value, map, data, size);
        }
        JSRT_ClearPendingException(ctx);
      }

      // 5-9. Map, Set, Date, RegExp and Boolean/Number/String wrappers.
      //      These are detected with instanceof against the corresponding
      //      global constructor, which is more reliable than comparing
      //      constructor.name strings.
      {
        // Use engine internal brand checks: these are what Node's serializer
        // relies on and cannot be fooled by monkey-patching global constructors.
        if (JS_IsMap(value))
          return JSRT_CloneMapValue(ctx, value, map);
        if (JS_IsSet(value))
          return JSRT_CloneSetValue(ctx, value, map);
        if (JS_IsDate(value))
          return JSRT_CloneDate(ctx, value);
        if (JS_IsRegExp(value))
          return JSRT_CloneRegExp(ctx, value);
        // Boolean/Number/String wrappers have no brand API; use cached ctors.
        if (JSRT_IsInstanceOfCtor(ctx, value, map->ctor_boolean) ||
            JSRT_IsInstanceOfCtor(ctx, value, map->ctor_number) ||
            JSRT_IsInstanceOfCtor(ctx, value, map->ctor_string))
          return JSRT_CloneWrapper(ctx, value, map);
      }

      // 10. Default: plain object
      return JSRT_CloneObject(ctx, value, map);
    }

    default:
      // Unsupported type
      return JS_ThrowTypeError(ctx, "Cannot clone this type of value");
  }
}

static JSValue JSRT_StructuredClone(JSContext* ctx, JSValueConst this_val, int argc,
                                    JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "structuredClone requires 1 argument");
  }

  // Read the optional `transfer` option from the second argument. Per the HTML
  // spec, `structuredClone(value, { transfer })` accepts a list of transferable
  // objects (ArrayBuffers). Each transferred ArrayBuffer is detached from the
  // original after cloning and its bytes are owned by the clone.
  JSValue transfer_list = JS_UNDEFINED;
  if (argc >= 2 && JS_IsObject(argv[1])) {
    transfer_list = JS_GetPropertyStr(ctx, argv[1], "transfer");
    if (JS_IsException(transfer_list)) {
      JSRT_ClearPendingException(ctx);
      transfer_list = JS_UNDEFINED;
    } else if (JS_IsNull(transfer_list)) {
      JS_FreeValue(ctx, transfer_list);
      transfer_list = JS_UNDEFINED;
    }
  }

  JSRT_CloneMap* map = JSRT_CloneMapNew();
  JSRT_CloneCacheConstructors(ctx, map);

  // Pre-build the transfer map so that the cloning algorithm picks up the
  // transferred clones for the listed ArrayBuffers instead of copying them.
  JSRT_TransferNode* transfer_nodes = NULL;
  if (!JS_IsUndefined(transfer_list)) {
    transfer_nodes = JSRT_BuildTransferMap(ctx, transfer_list, map);
  }

  JSValue result = JSRT_CloneValueInternal(ctx, argv[0], map);

  // Once cloning is complete (or has thrown), detach all of the original
  // ArrayBuffers that were transferred. The clone owns its own copy of the
  // bytes, so detaching the originals is safe.
  JSRT_DetachTransferList(ctx, transfer_nodes);

  JSRT_CloneMapFree(ctx, map);
  JS_FreeValue(ctx, transfer_list);

  return result;
}

// Setup function
void JSRT_RuntimeSetupStdClone(JSRT_Runtime* rt) {
  JSContext* ctx = rt->ctx;

  JSRT_Debug("JSRT_RuntimeSetupStdClone: initializing Structured Clone API");

  // Add structuredClone as a global function
  JS_SetPropertyStr(ctx, rt->global, "structuredClone",
                    JS_NewCFunction(ctx, JSRT_StructuredClone, "structuredClone", 1));

  JSRT_Debug("Structured Clone API setup completed");
}
