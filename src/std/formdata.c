#include "formdata.h"

#include <quickjs.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../util/debug.h"

// Forward declare class ID
__thread JSClassID JSRT_FormDataClassID;

// FormData entry
typedef struct JSRT_FormDataEntry {
  char* name;
  JSValue value;
  char* filename;  // For File entries
  struct JSRT_FormDataEntry* next;
} JSRT_FormDataEntry;

// FormData implementation
typedef struct {
  JSRT_FormDataEntry* entries;
  JSRT_FormDataEntry* tail;  // Tail pointer for FIFO order
} JSRT_FormData;

static void JSRT_FormDataEntryFree(JSRuntime* rt, JSRT_FormDataEntry* entry) {
  if (entry) {
    free(entry->name);
    free(entry->filename);
    JS_FreeValueRT(rt, entry->value);
    free(entry);
  }
}

static void JSRT_FormDataFinalize(JSRuntime* rt, JSValue val) {
  JSRT_FormData* formdata = JS_GetOpaque(val, JSRT_FormDataClassID);
  if (formdata) {
    JSRT_FormDataEntry* entry = formdata->entries;
    while (entry) {
      JSRT_FormDataEntry* next = entry->next;
      JSRT_FormDataEntryFree(rt, entry);
      entry = next;
    }
    free(formdata);
  }
}

static JSClassDef JSRT_FormDataClass = {
    .class_name = "FormData",
    .finalizer = JSRT_FormDataFinalize,
};

static JSValue JSRT_FormDataConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  JSRT_FormData* formdata = malloc(sizeof(JSRT_FormData));
  formdata->entries = NULL;
  formdata->tail = NULL;

  JSValue obj = JS_NewObjectClass(ctx, JSRT_FormDataClassID);
  JS_SetOpaque(obj, formdata);
  return obj;
}

static JSRT_FormDataEntry* JSRT_FormDataFindEntry(JSRT_FormData* formdata, const char* name) {
  JSRT_FormDataEntry* entry = formdata->entries;
  while (entry) {
    if (strcmp(entry->name, name) == 0) {
      return entry;
    }
    entry = entry->next;
  }
  return NULL;
}

static void JSRT_FormDataAddEntry(JSContext* ctx, JSRT_FormData* formdata, const char* name, JSValue value,
                                  const char* filename) {
  JSRT_FormDataEntry* entry = malloc(sizeof(JSRT_FormDataEntry));
  entry->name = strdup(name);
  entry->value = JS_DupValue(ctx, value);
  entry->filename = filename ? strdup(filename) : NULL;
  entry->next = NULL;
  // Append at tail for FIFO (insertion) order per spec
  if (formdata->tail) {
    formdata->tail->next = entry;
  } else {
    formdata->entries = entry;
  }
  formdata->tail = entry;
}

static void JSRT_FormDataRemoveEntry(JSRuntime* rt, JSRT_FormData* formdata, const char* name) {
  // Remove ALL entries matching name (per spec)
  JSRT_FormDataEntry** entry = &formdata->entries;
  while (*entry) {
    if (strcmp((*entry)->name, name) == 0) {
      JSRT_FormDataEntry* to_remove = *entry;
      *entry = (*entry)->next;
      // Update tail if we removed the last entry
      if (to_remove == formdata->tail) {
        // Find new tail: if *entry is NULL, tail is the previous node;
        // but since we are in a singly linked list, we need to recompute
        if (*entry == NULL) {
          // We removed the tail; find the new tail
          JSRT_FormDataEntry* p = formdata->entries;
          if (p) {
            while (p->next) p = p->next;
            formdata->tail = p;
          } else {
            formdata->tail = NULL;
          }
        }
        // else: tail didn't change since there are more entries after
      }
      JSRT_FormDataEntryFree(rt, to_remove);
    } else {
      entry = &(*entry)->next;
    }
  }
  // If list is now empty, ensure tail is NULL
  if (formdata->entries == NULL) {
    formdata->tail = NULL;
  }
}

static JSValue JSRT_FormDataAppend(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_FormData* formdata = JS_GetOpaque(this_val, JSRT_FormDataClassID);
  if (!formdata) {
    return JS_EXCEPTION;
  }

  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "FormData.append requires at least 2 arguments");
  }

  const char* name = JS_ToCString(ctx, argv[0]);
  const char* filename = (argc > 2 && JS_IsString(argv[2])) ? JS_ToCString(ctx, argv[2]) : NULL;

  JSRT_FormDataAddEntry(ctx, formdata, name, argv[1], filename);

  JS_FreeCString(ctx, name);
  if (filename)
    JS_FreeCString(ctx, filename);

  return JS_UNDEFINED;
}

static JSValue JSRT_FormDataDelete(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_FormData* formdata = JS_GetOpaque(this_val, JSRT_FormDataClassID);
  if (!formdata) {
    return JS_EXCEPTION;
  }

  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "FormData.delete requires 1 argument");
  }

  const char* name = JS_ToCString(ctx, argv[0]);
  JSRT_FormDataRemoveEntry(JS_GetRuntime(ctx), formdata, name);
  JS_FreeCString(ctx, name);

  return JS_UNDEFINED;
}

static JSValue JSRT_FormDataGet(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_FormData* formdata = JS_GetOpaque(this_val, JSRT_FormDataClassID);
  if (!formdata) {
    return JS_EXCEPTION;
  }

  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "FormData.get requires 1 argument");
  }

  const char* name = JS_ToCString(ctx, argv[0]);
  JSRT_FormDataEntry* entry = JSRT_FormDataFindEntry(formdata, name);
  JS_FreeCString(ctx, name);

  if (entry) {
    return JS_DupValue(ctx, entry->value);
  }

  return JS_NULL;
}

static JSValue JSRT_FormDataGetAll(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_FormData* formdata = JS_GetOpaque(this_val, JSRT_FormDataClassID);
  if (!formdata) {
    return JS_EXCEPTION;
  }

  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "FormData.getAll requires 1 argument");
  }

  const char* name = JS_ToCString(ctx, argv[0]);
  JSValue result = JS_NewArray(ctx);
  uint32_t index = 0;

  JSRT_FormDataEntry* entry = formdata->entries;
  while (entry) {
    if (strcmp(entry->name, name) == 0) {
      JS_SetPropertyUint32(ctx, result, index++, JS_DupValue(ctx, entry->value));
    }
    entry = entry->next;
  }

  JS_FreeCString(ctx, name);
  return result;
}

static JSValue JSRT_FormDataHas(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_FormData* formdata = JS_GetOpaque(this_val, JSRT_FormDataClassID);
  if (!formdata) {
    return JS_EXCEPTION;
  }

  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "FormData.has requires 1 argument");
  }

  const char* name = JS_ToCString(ctx, argv[0]);
  JSRT_FormDataEntry* entry = JSRT_FormDataFindEntry(formdata, name);
  JS_FreeCString(ctx, name);

  return JS_NewBool(ctx, entry != NULL);
}

static JSValue JSRT_FormDataSet(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_FormData* formdata = JS_GetOpaque(this_val, JSRT_FormDataClassID);
  if (!formdata) {
    return JS_EXCEPTION;
  }

  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "FormData.set requires at least 2 arguments");
  }

  const char* name = JS_ToCString(ctx, argv[0]);

  // Remove existing entry
  JSRT_FormDataRemoveEntry(JS_GetRuntime(ctx), formdata, name);

  // Add new entry
  const char* filename = (argc > 2 && JS_IsString(argv[2])) ? JS_ToCString(ctx, argv[2]) : NULL;
  JSRT_FormDataAddEntry(ctx, formdata, name, argv[1], filename);

  JS_FreeCString(ctx, name);
  if (filename)
    JS_FreeCString(ctx, filename);

  return JS_UNDEFINED;
}

static JSValue JSRT_FormDataForEach(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_FormData* formdata = JS_GetOpaque(this_val, JSRT_FormDataClassID);
  if (!formdata) {
    return JS_EXCEPTION;
  }

  if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
    return JS_ThrowTypeError(ctx, "FormData.forEach requires a function argument");
  }

  JSValue callback = argv[0];
  JSValue thisArg = (argc > 1) ? argv[1] : JS_UNDEFINED;

  JSRT_FormDataEntry* entry = formdata->entries;
  while (entry) {
    JSValue args[] = {JS_DupValue(ctx, entry->value), JS_NewString(ctx, entry->name), JS_DupValue(ctx, this_val)};
    JSValue result = JS_Call(ctx, callback, thisArg, 3, args);

    // Free the arguments
    for (int i = 0; i < 3; i++) {
      JS_FreeValue(ctx, args[i]);
    }

    if (JS_IsException(result)) {
      return result;
    }
    JS_FreeValue(ctx, result);

    entry = entry->next;
  }

  return JS_UNDEFINED;
}

static JSValue JSRT_FormDataEntries(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_FormData* formdata = JS_GetOpaque(this_val, JSRT_FormDataClassID);
  if (!formdata) {
    return JS_EXCEPTION;
  }

  // Return an array of [name, value] pairs (simplified iterator)
  JSValue result = JS_NewArray(ctx);
  uint32_t index = 0;
  JSRT_FormDataEntry* entry = formdata->entries;
  while (entry) {
    JSValue pair = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, pair, 0, JS_NewString(ctx, entry->name));
    JS_SetPropertyUint32(ctx, pair, 1, JS_DupValue(ctx, entry->value));
    // JS_SetPropertyUint32 consumes the value, so no JS_FreeValue needed for pair
    JS_SetPropertyUint32(ctx, result, index++, pair);
    entry = entry->next;
  }
  return result;
}

/*
 * FormData[Symbol.iterator]() - the iterable protocol.
 *
 * The result has to be an *iterator* (an object with a next() method), not a
 * plain array: `for (const [k, v] of fd)` calls next() on what
 * Symbol.iterator() returns, and an array has no next() method - the
 * "not a function" TypeError that this replaces.
 *
 * The entries array is built first and then handed to Array.prototype's
 * iterator, so the iteration order and the [name, value] pairs match
 * FormData.prototype.entries().
 */
static JSValue JSRT_FormDataIterator(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue entries = JSRT_FormDataEntries(ctx, this_val, argc, argv);
  if (JS_IsException(entries)) {
    return JS_EXCEPTION;
  }

  JSValue global = JS_GetGlobalObject(ctx);
  JSValue array_ctor = JS_GetPropertyStr(ctx, global, "Array");
  JS_FreeValue(ctx, global);
  if (JS_IsException(array_ctor)) {
    JS_FreeValue(ctx, entries);
    return JS_EXCEPTION;
  }

  JSValue values_fn = JS_GetPropertyStr(ctx, array_ctor, "prototype");
  JS_FreeValue(ctx, array_ctor);
  if (JS_IsException(values_fn)) {
    JS_FreeValue(ctx, entries);
    return JS_EXCEPTION;
  }

  JSValue iter_fn = JS_GetPropertyStr(ctx, values_fn, "values");
  JS_FreeValue(ctx, values_fn);
  if (JS_IsException(iter_fn)) {
    JS_FreeValue(ctx, entries);
    return JS_EXCEPTION;
  }

  JSValue iterator = JS_Call(ctx, iter_fn, entries, 0, NULL);
  JS_FreeValue(ctx, iter_fn);
  JS_FreeValue(ctx, entries);
  return iterator;
}

static JSValue JSRT_FormDataKeys(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_FormData* formdata = JS_GetOpaque(this_val, JSRT_FormDataClassID);
  if (!formdata) {
    return JS_EXCEPTION;
  }

  JSValue result = JS_NewArray(ctx);
  uint32_t index = 0;
  JSRT_FormDataEntry* entry = formdata->entries;
  while (entry) {
    JS_SetPropertyUint32(ctx, result, index++, JS_NewString(ctx, entry->name));
    entry = entry->next;
  }
  return result;
}

static JSValue JSRT_FormDataValues(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_FormData* formdata = JS_GetOpaque(this_val, JSRT_FormDataClassID);
  if (!formdata) {
    return JS_EXCEPTION;
  }

  JSValue result = JS_NewArray(ctx);
  uint32_t index = 0;
  JSRT_FormDataEntry* entry = formdata->entries;
  while (entry) {
    JS_SetPropertyUint32(ctx, result, index++, JS_DupValue(ctx, entry->value));
    entry = entry->next;
  }
  return result;
}

void JSRT_RuntimeSetupStdFormData(JSRT_Runtime* rt) {
  JSRT_Debug("JSRT_RuntimeSetupStdFormData: initializing FormData API");

  JSContext* ctx = rt->ctx;

  // Register FormData class
  JS_NewClassID(&JSRT_FormDataClassID);
  JS_NewClass(rt->rt, JSRT_FormDataClassID, &JSRT_FormDataClass);

  JSValue formdata_proto = JS_NewObject(ctx);

  // Methods
  JS_SetPropertyStr(ctx, formdata_proto, "append", JS_NewCFunction(ctx, JSRT_FormDataAppend, "append", 2));
  JS_SetPropertyStr(ctx, formdata_proto, "delete", JS_NewCFunction(ctx, JSRT_FormDataDelete, "delete", 1));
  JS_SetPropertyStr(ctx, formdata_proto, "get", JS_NewCFunction(ctx, JSRT_FormDataGet, "get", 1));
  JS_SetPropertyStr(ctx, formdata_proto, "getAll", JS_NewCFunction(ctx, JSRT_FormDataGetAll, "getAll", 1));
  JS_SetPropertyStr(ctx, formdata_proto, "has", JS_NewCFunction(ctx, JSRT_FormDataHas, "has", 1));
  JS_SetPropertyStr(ctx, formdata_proto, "set", JS_NewCFunction(ctx, JSRT_FormDataSet, "set", 2));
  JS_SetPropertyStr(ctx, formdata_proto, "forEach", JS_NewCFunction(ctx, JSRT_FormDataForEach, "forEach", 1));
  JS_SetPropertyStr(ctx, formdata_proto, "entries", JS_NewCFunction(ctx, JSRT_FormDataEntries, "entries", 0));
  JS_SetPropertyStr(ctx, formdata_proto, "keys", JS_NewCFunction(ctx, JSRT_FormDataKeys, "keys", 0));
  JS_SetPropertyStr(ctx, formdata_proto, "values", JS_NewCFunction(ctx, JSRT_FormDataValues, "values", 0));
  /*
   * Symbol.iterator aliases to entries() per spec.
   *
   * Registering the literal string "[Symbol.iterator]" created an ordinary
   * property with that name, so `for (const [k, v] of formData)` threw
   * "object is not iterable". The well-known symbol has to be looked up on
   * the global Symbol object and used as the property key.
   */
  {
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue sym_ctor = JS_GetPropertyStr(ctx, global, "Symbol");
    JS_FreeValue(ctx, global);
    if (!JS_IsException(sym_ctor) && JS_IsObject(sym_ctor)) {
      JSValue iterator_sym = JS_GetPropertyStr(ctx, sym_ctor, "iterator");
      if (!JS_IsException(iterator_sym) && JS_IsSymbol(iterator_sym)) {
        JS_DefinePropertyValue(ctx, formdata_proto, JS_ValueToAtom(ctx, iterator_sym),
                               JS_NewCFunction(ctx, JSRT_FormDataIterator, "[Symbol.iterator]", 0),
                               JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
      }
      JS_FreeValue(ctx, iterator_sym);
    }
    JS_FreeValue(ctx, sym_ctor);
  }

  JS_SetClassProto(ctx, JSRT_FormDataClassID, formdata_proto);

  JSValue formdata_ctor = JS_NewCFunction2(ctx, JSRT_FormDataConstructor, "FormData", 1, JS_CFUNC_constructor, 0);
  JS_SetConstructor(ctx, formdata_ctor, formdata_proto);
  JS_SetPropertyStr(ctx, rt->global, "FormData", formdata_ctor);
}