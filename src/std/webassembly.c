#include <string.h>
#include <stdlib.h>
#include "../runtime.h"
#include "../util/debug.h"
#include "../util/jsutils.h"
#include "../wasm/wasm3_runtime.h"
#include "webassembly.h"

#include <wasm3.h>
#include <m3_api_libc.h>
#include <m3_env.h>

/* --- Constants --- */
#define QJS_WASM_MAX_ARGS 1024
#define QJS_WASM_MAX_RETS 1024
#define QJS_WASM_DEFAULT_STACK_SIZE (512 * 1024)

/* --- Helper macros --- */
#define countof(arr) (sizeof(arr) / sizeof((arr)[0]))

#define qjs_def_func(proto, name, fn, argc) \
  JS_SetPropertyStr(ctx, proto, name, JS_NewCFunction(ctx, fn, name, argc))

#define qjs_def_get(proto, name, fn) \
  do { \
    JSAtom atom = JS_NewAtom(ctx, name); \
    JS_DefinePropertyGetSet(ctx, proto, atom, \
      JS_NewCFunction(ctx, fn, "get " name, 0), JS_UNDEFINED, \
      JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE); \
    JS_FreeAtom(ctx, atom); \
  } while(0)

static M3Result qjs_wasm_js_error = "JS error was thrown";

/* --- Class IDs --- */
static __thread JSClassID js_wasm_memory_class_id;
static __thread JSClassID js_wasm_table_class_id;
static __thread JSClassID js_wasm_func_class_id;
static __thread JSClassID js_wasm_module_class_id;
static __thread JSClassID js_wasm_global_class_id;
static __thread JSClassID js_wasm_instance_class_id;

/* --- Type conversion helpers --- */

static int nx__wasm_towebassemblyvalue(JSContext *ctx, JSValueConst val, M3ValueType type, void *stack)
{
    int r = 0;
    switch (type) {
        case c_m3Type_i32: {
            r = JS_ToInt32(ctx, (int32_t *)stack, val);
            break;
        };
        case c_m3Type_i64: {
            if (JS_IsBigInt(ctx, val)) {
                r = JS_ToBigInt64(ctx, (int64_t *)stack, val);
            } else {
                double d;
                r = JS_ToFloat64(ctx, &d, val);
                if (r == 0) {
                    *(int64_t *)stack = (int64_t)d;
                }
            }
            break;
        };
        case c_m3Type_f32: {
            double d;
            r = JS_ToFloat64(ctx, &d, val);
            if (r == 0) {
                *(float *)stack = (float)d;
            }
            break;
        };
        case c_m3Type_f64: {
            r = JS_ToFloat64(ctx, (double *)stack, val);
            break;
        };
        case c_m3Type_none:
        case c_m3Type_unknown: {
            break;
        }
    }
    return r;
}

static JSValue nx__wasm_tojsvalue(JSContext *ctx, M3ValueType type, const void *stack)
{
    switch (type) {
        case c_m3Type_i32: {
            int32_t val = *(int32_t *)stack;
            return JS_NewInt32(ctx, val);
        }
        case c_m3Type_i64: {
            int64_t val = *(int64_t *)stack;
            if (val == (int32_t)val)
                return JS_NewInt32(ctx, (int32_t)val);
            else
                return JS_NewBigInt64(ctx, val);
        }
        case c_m3Type_f32: {
            float val = *(float *)stack;
            return JS_NewFloat64(ctx, (double)val);
        }
        case c_m3Type_f64: {
            double val = *(double *)stack;
            return JS_NewFloat64(ctx, val);
        }
        default:
            return JS_UNDEFINED;
    }
}

JSValue nx_throw_wasm_error(JSContext *ctx, const char *name, M3Result r)
{
    JSValue obj = JS_NewError(ctx);
    JS_DefinePropertyValueStr(ctx, obj, "message", JS_NewString(ctx, r), JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, obj, "wasmError", JS_NewString(ctx, name), JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    if (JS_IsException(obj))
        obj = JS_NULL;
    return JS_Throw(ctx, obj);
}

static char qjs_wasm_type_to_char(M3ValueType type)
{
    switch (type) {
        case c_m3Type_none: return 'v';
        case c_m3Type_i32: return 'i';
        case c_m3Type_i64: return 'I';
        case c_m3Type_f32: return 'f';
        case c_m3Type_f64: return 'F';
        default: return 0;
    }
}

static void qjs_wasm_create_signature(IM3Function func, char *sig, size_t sig_size)
{
    u32 argc = m3_GetArgCount(func);
    u32 retc = m3_GetRetCount(func);
    size_t pos = 0;
    for (u32 i = 0; i < retc && pos < sig_size - 1; ++i) {
        sig[pos++] = qjs_wasm_type_to_char(m3_GetRetType(func, i));
    }
    if (pos < sig_size - 1) {
        sig[pos++] = '(';
    }
    for (u32 i = 0; i < argc && pos < sig_size - 1; ++i) {
        sig[pos++] = qjs_wasm_type_to_char(m3_GetArgType(func, i));
    }
    if (pos < sig_size - 1) {
        sig[pos++] = ')';
    }
    sig[pos] = '\0';
}

/* --- Memory class --- */

typedef struct {
    IM3Memory mem;
    IM3Runtime runtime;
    bool needs_free;
    int is_shared;
    JSValue cached_buffer;
    size_t cached_buffer_len;
} qjs_wasm_memory_t;

static qjs_wasm_memory_t *qjs_wasm_memory_get(JSContext *ctx, JSValueConst obj)
{
    return JS_GetOpaque2(ctx, obj, js_wasm_memory_class_id);
}

static void finalizer_wasm_memory(JSRuntime *rt, JSValue val)
{
    qjs_wasm_memory_t *data = JS_GetOpaque(val, js_wasm_memory_class_id);
    if (data) {
        if (!JS_IsUndefined(data->cached_buffer)) {
            JS_FreeValueRT(rt, data->cached_buffer);
        }
        if (data->needs_free) {
            if (data->mem) {
                m3_FreeMemory(data->mem);
            }
            if (data->runtime) {
                m3_FreeRuntime(data->runtime);
            }
        }
        js_free_rt(rt, data);
    }
}

static void gc_mark_wasm_memory(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func)
{
    qjs_wasm_memory_t *data = JS_GetOpaque(val, js_wasm_memory_class_id);
    if (data && !JS_IsUndefined(data->cached_buffer)) {
        JS_MarkValue(rt, data->cached_buffer, mark_func);
    }
}

static JSValue qjs_wasm_memory_new_(JSContext *ctx)
{
    qjs_wasm_memory_t *data = js_mallocz(ctx, sizeof(qjs_wasm_memory_t));
    if (!data) {
        JS_ThrowOutOfMemory(ctx);
        return JS_EXCEPTION;
    }
    data->cached_buffer = JS_UNDEFINED;
    data->cached_buffer_len = 0;
    JSValue obj = JS_NewObjectClass(ctx, js_wasm_memory_class_id);
    if (JS_IsException(obj)) {
        js_free(ctx, data);
        return JS_EXCEPTION;
    }
    JS_SetOpaque(obj, data);
    return obj;
}

/* --- Table class --- */

typedef struct {
    IM3Table table;
    u32 *table_size;
    bool needs_free;
} qjs_wasm_table_t;

static qjs_wasm_table_t *qjs_wasm_table_get(JSContext *ctx, JSValueConst obj)
{
    return JS_GetOpaque2(ctx, obj, js_wasm_table_class_id);
}

static void finalizer_wasm_table(JSRuntime *rt, JSValue val)
{
    qjs_wasm_table_t *data = JS_GetOpaque(val, js_wasm_table_class_id);
    if (data) {
        if (data->needs_free && data->table) {
            m3_FreeTable(data->table);
        }
        js_free_rt(rt, data);
    }
}

static JSValue qjs_wasm_table_new_(JSContext *ctx)
{
    qjs_wasm_table_t *data = js_mallocz(ctx, sizeof(qjs_wasm_table_t));
    if (!data) {
        JS_ThrowOutOfMemory(ctx);
        return JS_EXCEPTION;
    }
    JSValue obj = JS_NewObjectClass(ctx, js_wasm_table_class_id);
    if (JS_IsException(obj)) {
        js_free(ctx, data);
        return JS_EXCEPTION;
    }
    JS_SetOpaque(obj, data);
    return obj;
}

/* --- Exported Function class --- */

typedef struct {
    IM3Function function;
    JSValue instance;
} qjs_wasm_exported_func_t;

static qjs_wasm_exported_func_t *qjs_wasm_exported_func_get(JSContext *ctx, JSValueConst obj)
{
    return JS_GetOpaque2(ctx, obj, js_wasm_func_class_id);
}

static void finalizer_wasm_exported_func(JSRuntime *rt, JSValue val)
{
    qjs_wasm_exported_func_t *data = JS_GetOpaque(val, js_wasm_func_class_id);
    if (data) {
        if (!JS_IsUndefined(data->instance)) {
            JS_FreeValueRT(rt, data->instance);
        }
        js_free_rt(rt, data);
    }
}

static void gc_mark_wasm_exported_func(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func)
{
    qjs_wasm_exported_func_t *data = JS_GetOpaque(val, js_wasm_func_class_id);
    if (data && !JS_IsUndefined(data->instance)) {
        JS_MarkValue(rt, data->instance, mark_func);
    }
}

static JSValue qjs_wasm_exported_func_new(JSContext *ctx, IM3Function func)
{
    qjs_wasm_exported_func_t *data = js_mallocz(ctx, sizeof(qjs_wasm_exported_func_t));
    if (!data) {
        JS_ThrowOutOfMemory(ctx);
        return JS_EXCEPTION;
    }
    data->function = func;
    data->instance = JS_UNDEFINED;
    JSValue obj = JS_NewObjectClass(ctx, js_wasm_func_class_id);
    if (JS_IsException(obj)) {
        js_free(ctx, data);
        return JS_EXCEPTION;
    }
    JS_SetOpaque(obj, data);
    return obj;
}

/* --- Module class --- */

typedef struct {
    IM3Module module;
    uint8_t *data;
    size_t size;
    JSValue js_buffer;
} qjs_wasm_module_t;

static qjs_wasm_module_t *qjs_wasm_module_get(JSContext *ctx, JSValueConst obj)
{
    return JS_GetOpaque2(ctx, obj, js_wasm_module_class_id);
}

static void finalizer_wasm_module(JSRuntime *rt, JSValue val)
{
    qjs_wasm_module_t *m = JS_GetOpaque(val, js_wasm_module_class_id);
    if (m) {
        if (m->module) m3_FreeModule(m->module);
        /* Free the owned WASM data copy (allocated in qjs_wasm_new_module to
         * keep wasm3's internal pointers stable). Must be freed AFTER
         * m3_FreeModule, since the module's internal pointers reference it. */
        if (m->data) {
            js_free_rt(rt, (void*)m->data);
            m->data = NULL;
        }
        if (!JS_IsUndefined(m->js_buffer)) {
            JS_FreeValueRT(rt, m->js_buffer);
        }
        js_free_rt(rt, m);
    }
}

static void gc_mark_wasm_module(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func)
{
    qjs_wasm_module_t *m = JS_GetOpaque(val, js_wasm_module_class_id);
    if (m && !JS_IsUndefined(m->js_buffer)) {
        JS_MarkValue(rt, m->js_buffer, mark_func);
    }
}

/* --- Global class --- */

typedef struct {
    IM3Global global;
} qjs_wasm_global_t;

static qjs_wasm_global_t *qjs_wasm_global_get(JSContext *ctx, JSValueConst obj)
{
    return JS_GetOpaque2(ctx, obj, js_wasm_global_class_id);
}

static void finalizer_wasm_global(JSRuntime *rt, JSValue val)
{
    qjs_wasm_global_t *g = JS_GetOpaque(val, js_wasm_global_class_id);
    if (g) {
        g->global = NULL;
        js_free_rt(rt, g);
    }
}

static JSValue qjs_wasm_new_global(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    qjs_wasm_global_t *g = js_mallocz(ctx, sizeof(qjs_wasm_global_t));
    if (!g) {
        JS_ThrowOutOfMemory(ctx);
        return JS_EXCEPTION;
    }
    JSValue obj = JS_NewObjectClass(ctx, js_wasm_global_class_id);
    if (JS_IsException(obj)) {
        js_free(ctx, g);
        return JS_EXCEPTION;
    }
    JS_SetOpaque(obj, g);
    g->global = NULL;
    return obj;
}

static JSValue qjs_wasm_global_value_get(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    qjs_wasm_global_t *g = qjs_wasm_global_get(ctx, argv[0]);
    if (!g) return JS_EXCEPTION;

    IM3Global global = g->global;
    if (!global) {
        return JS_ThrowTypeError(ctx, "Global not defined");
    }

    M3TaggedValue val;
    M3Result r = m3_GetGlobal(global, &val);
    if (r) {
        return nx_throw_wasm_error(ctx, "LinkError", r);
    }
    return nx__wasm_tojsvalue(ctx, val.type, &val.value);
}

static JSValue qjs_wasm_global_value_set(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    qjs_wasm_global_t *g = qjs_wasm_global_get(ctx, argv[0]);
    if (!g) return JS_EXCEPTION;

    IM3Global global = g->global;
    if (!global) {
        return JS_ThrowTypeError(ctx, "Global not defined");
    }

    if (!global->isMutable) {
        return JS_ThrowTypeError(ctx, "Cannot set value of an immutable global");
    }

    M3TaggedValue val;
    val.type = global->type;
    if (nx__wasm_towebassemblyvalue(ctx, argv[1], global->type, &val.value))
        return JS_EXCEPTION;

    m3_SetGlobal(global, &val);
    return JS_UNDEFINED;
}

/* --- Instance class --- */

typedef struct {
    JSContext *ctx;
    JSValue func;
} qjs_wasm_imported_func_t;

typedef struct {
    IM3Runtime runtime;
    IM3Module module;
    IM3Memory memory;
    bool loaded;
    qjs_wasm_imported_func_t **imported_funcs;
    size_t num_imported_funcs;
    JSValue imported_memory;
    JSValue imported_table;
    JSValue *imported_globals;
    size_t num_imported_globals;
} qjs_wasm_instance_t;

static void finalizer_wasm_instance(JSRuntime *rt, JSValue val)
{
    qjs_wasm_instance_t *i = JS_GetOpaque(val, js_wasm_instance_class_id);
    if (i) {
        if (i->imported_funcs) {
            for (size_t j = 0; j < i->num_imported_funcs; j++) {
                qjs_wasm_imported_func_t *imported = i->imported_funcs[j];
                if (imported) {
                    JS_FreeValueRT(rt, imported->func);
                    js_free_rt(rt, imported);
                }
            }
            js_free_rt(rt, i->imported_funcs);
        }
        if (!JS_IsUndefined(i->imported_memory)) {
            JS_FreeValueRT(rt, i->imported_memory);
        }
        if (!JS_IsUndefined(i->imported_table)) {
            JS_FreeValueRT(rt, i->imported_table);
        }
        if (i->imported_globals) {
            for (size_t j = 0; j < i->num_imported_globals; j++) {
                if (!JS_IsUndefined(i->imported_globals[j])) {
                    JS_FreeValueRT(rt, i->imported_globals[j]);
                }
            }
            js_free_rt(rt, i->imported_globals);
        }
        if (i->runtime) {
            m3_FreeRuntime(i->runtime);
        } else if (i->module && !i->loaded) {
            m3_FreeModule(i->module);
        }
        js_free_rt(rt, i);
    }
}

static void gc_mark_wasm_instance(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func)
{
    qjs_wasm_instance_t *i = JS_GetOpaque(val, js_wasm_instance_class_id);
    if (!i) return;

    if (i->imported_funcs) {
        for (size_t j = 0; j < i->num_imported_funcs; j++) {
            qjs_wasm_imported_func_t *imported = i->imported_funcs[j];
            if (imported && !JS_IsUndefined(imported->func)) {
                JS_MarkValue(rt, imported->func, mark_func);
            }
        }
    }
    if (!JS_IsUndefined(i->imported_memory)) {
        JS_MarkValue(rt, i->imported_memory, mark_func);
    }
    if (!JS_IsUndefined(i->imported_table)) {
        JS_MarkValue(rt, i->imported_table, mark_func);
    }
    if (i->imported_globals) {
        for (size_t j = 0; j < i->num_imported_globals; j++) {
            if (!JS_IsUndefined(i->imported_globals[j])) {
                JS_MarkValue(rt, i->imported_globals[j], mark_func);
            }
        }
    }
}

/* --- Module constructor --- */

static JSValue qjs_wasm_new_module(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    IM3Environment env = jsrt_wasm3_get_env();
    if (!env) {
        JS_ThrowInternalError(ctx, "Failed to create wasm3 environment");
        return JS_EXCEPTION;
    }

    JSValue obj = JS_NewObjectClass(ctx, js_wasm_module_class_id);
    if (JS_IsException(obj)) {
        return obj;
    }

    qjs_wasm_module_t *m = js_mallocz(ctx, sizeof(qjs_wasm_module_t));
    if (!m) {
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }
    m->js_buffer = JS_UNDEFINED;
    JS_SetOpaque(obj, m);

    /* Unified binary extraction: ArrayBuffer / SharedArrayBuffer / TypedArray /
     * DataView with byteOffset folded in. jsrt_typed_array_data() uses
     * side-effect-free class guards, so a wrong-type probe no longer leaves a
     * TypeError pending in ctx (the catvod-regression class of bug).
     *
     * wasm3's m3_ParseModule keeps pointers into the input buffer, so we must
     * keep the backing ArrayBuffer alive until bytes are copied into m->data
     * below. The helper returns a GC-managed pointer and does not retain a
     * reference, so take an explicit holder here with the same guarded API
     * (JS_GetTypedArrayBuffer on a TypedArray, JS_GetDataViewBuffer on a
     * DataView, JS_DupValue on a plain ArrayBuffer). */
    JSValue ab_holder = JS_UNDEFINED;
    if (JS_IsArrayBuffer(argv[0])) {
        ab_holder = JS_DupValue(ctx, argv[0]);
    } else if (JS_IsTypedArray(argv[0])) {
        ab_holder = JS_GetTypedArrayBuffer(ctx, argv[0], NULL, NULL, NULL);
    } else if (JS_IsDataView(argv[0])) {
        ab_holder = JS_GetDataViewBuffer(ctx, argv[0], NULL, NULL, NULL);
    }
    jsrt_str_t input_view;
    size_t size;
    uint8_t *buf = JS_IsException(jsrt_typed_array_data(ctx, argv[0], &input_view))
                       ? NULL
                       : (uint8_t *)input_view.start;
    if (buf) {
        size = input_view.length;
    }
    if (!buf || JS_IsException(ab_holder)) {
        if (!JS_IsException(ab_holder)) JS_FreeValue(ctx, ab_holder);
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }

    M3Result r = m3_ParseModule(env, &m->module, buf, size);
    if (r) {
        JS_FreeValue(ctx, obj);
        if (!JS_IsException(ab_holder)) JS_FreeValue(ctx, ab_holder);
        return nx_throw_wasm_error(ctx, "CompileError", r);
    }
    /* wasm3's m3_ParseModule does NOT copy the WASM binary data — it stores
     * pointers into the input buffer (e.g. moduleUtf8/fieldUtf8 in import
     * info). If the JS ArrayBuffer is GC'd or moved, those pointers become
     * dangling, causing heap-use-after-free when Instance is created later.
     * To prevent this, we copy the WASM data into a separately malloc'd
     * buffer owned by the module object, and re-parse using the copy. The
     * original ArrayBuffer reference (ab_holder) is released. */
    m->data = js_malloc(ctx, size);
    if (!m->data) {
        JS_FreeValue(ctx, obj);
        if (!JS_IsException(ab_holder)) JS_FreeValue(ctx, ab_holder);
        return JS_ThrowOutOfMemory(ctx);
    }
    memcpy((void*)m->data, buf, size);
    m->size = size;
    /* Re-parse using our owned copy so all internal pointers reference stable
     * memory that we control. */
    m3_FreeModule(m->module);
    r = m3_ParseModule(env, &m->module, (uint8_t*)m->data, size);
    if (r) {
        js_free(ctx, (void*)m->data);
        m->data = NULL;
        JS_FreeValue(ctx, obj);
        if (!JS_IsException(ab_holder)) JS_FreeValue(ctx, ab_holder);
        return nx_throw_wasm_error(ctx, "CompileError", r);
    }
    /* No longer need the JS ArrayBuffer reference — we have our own copy. */
    if (!JS_IsException(ab_holder)) JS_FreeValue(ctx, ab_holder);
    m->js_buffer = JS_UNDEFINED;

    return obj;
}

/* --- Import matching --- */

m3ApiRawFunction(qjs_wasm_imported_func)
{
    IM3Function func = _ctx->function;
    IM3FuncType funcType = func ? func->funcType : NULL;
    qjs_wasm_imported_func_t *js = _ctx->userdata;

    if (!js || !js->ctx || !funcType) {
        if (js && js->ctx) {
            JS_ThrowInternalError(js->ctx, "WASM function callback not properly initialized");
        }
        return qjs_wasm_js_error;
    }

    uint64_t *retValAddr = _sp;
    _sp += funcType->numRets;
    int numArgs = funcType->numArgs;

    JSValue *args = NULL;
    if (numArgs > 0) {
        if (numArgs > QJS_WASM_MAX_ARGS) {
            return m3Err_mallocFailed;
        }
        args = js_malloc(js->ctx, numArgs * sizeof(JSValue));
        if (!args) {
            return m3Err_mallocFailed;
        }
        for (int i = 0; i < numArgs; i++) {
            u8 type = funcType->types[funcType->numRets + i];
            args[i] = nx__wasm_tojsvalue(js->ctx, type, _sp);
            _sp++;
        }
    }

    JSValue ret_val = JS_Call(js->ctx, js->func, JS_NULL, numArgs, args);

    if (args) {
        for (int i = 0; i < numArgs; i++) {
            JS_FreeValue(js->ctx, args[i]);
        }
        js_free(js->ctx, args);
    }

    if (JS_IsException(ret_val)) {
        JS_FreeValue(js->ctx, ret_val);
        return qjs_wasm_js_error;
    }

    if (funcType->numRets > 0) {
        if (nx__wasm_towebassemblyvalue(js->ctx, ret_val, funcType->types[0], retValAddr)) {
            JS_FreeValue(js->ctx, ret_val);
            return qjs_wasm_js_error;
        }
    }

    JS_FreeValue(js->ctx, ret_val);
    m3ApiSuccess();
}

static JSValue find_matching_import(JSContext *ctx, M3ImportInfo *info, JSValue imports_array, size_t imports_array_length)
{
    for (size_t i = 0; i < imports_array_length; i++) {
        JSValue entry = JS_GetPropertyUint32(ctx, imports_array, i);
        JSValue module_val = JS_GetPropertyStr(ctx, entry, "module");
        const char *module_name = !JS_IsUndefined(module_val) ? JS_ToCString(ctx, module_val) : NULL;
        JS_FreeValue(ctx, module_val);

        if (!module_name || strcmp(info->moduleUtf8, module_name) != 0) {
            if (module_name) JS_FreeCString(ctx, module_name);
            JS_FreeValue(ctx, entry);
            continue;
        }
        JS_FreeCString(ctx, module_name);

        JSValue name_val = JS_GetPropertyStr(ctx, entry, "name");
        const char *field_name = !JS_IsUndefined(name_val) ? JS_ToCString(ctx, name_val) : NULL;
        JS_FreeValue(ctx, name_val);

        if (!field_name || strcmp(info->fieldUtf8, field_name) != 0) {
            if (field_name) JS_FreeCString(ctx, field_name);
            JS_FreeValue(ctx, entry);
            continue;
        }
        JS_FreeCString(ctx, field_name);

        return entry;
    }
    return JS_UNDEFINED;
}

/* --- Instance constructor --- */

#define OPAQUE_EXCEPTION() do { \
    JS_FreeValue(ctx, opaque); \
    return JS_EXCEPTION; \
} while(0)

#define INSTANCE_CLEANUP() do { \
    JS_FreeValue(ctx, exports_array); \
    JS_FreeValue(ctx, opaque); \
} while(0)

#define INSTANCE_EXCEPTION() do { \
    INSTANCE_CLEANUP(); \
    return JS_EXCEPTION; \
} while(0)

#define INSTANCE_ERROR_THROW(msg) do { \
    INSTANCE_CLEANUP(); \
    JS_ThrowInternalError(ctx, msg); \
    return JS_EXCEPTION; \
} while(0)

static JSValue qjs_wasm_new_instance(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    IM3Environment env = jsrt_wasm3_get_env();
    if (!env) {
        JS_ThrowInternalError(ctx, "wasm3 not initialized");
        return JS_EXCEPTION;
    }

    JSValue opaque = JS_NewObjectClass(ctx, js_wasm_instance_class_id);
    if (JS_IsException(opaque)) {
        return opaque;
    }

    qjs_wasm_instance_t *instance = js_mallocz(ctx, sizeof(qjs_wasm_instance_t));
    if (!instance) {
        JS_FreeValue(ctx, opaque);
        JS_ThrowOutOfMemory(ctx);
        return JS_EXCEPTION;
    }
    instance->imported_memory = JS_UNDEFINED;
    instance->imported_table = JS_UNDEFINED;
    JS_SetOpaque(opaque, instance);

    qjs_wasm_module_t *m = qjs_wasm_module_get(ctx, argv[0]);
    if (!m || !m->module || !m->data) {
        JS_FreeValue(ctx, opaque);
        JS_ThrowTypeError(ctx, "Invalid or uninitialized module");
        return JS_EXCEPTION;
    }

    M3Result r = m3_ParseModule(env, &instance->module, m->data, m->size);
    if (r) {
        JS_FreeValue(ctx, opaque);
        return nx_throw_wasm_error(ctx, "CompileError", r);
    }

    if (!instance->module) {
        JS_FreeValue(ctx, opaque);
        JS_ThrowTypeError(ctx, "Failed to parse module");
        return JS_EXCEPTION;
    }

    IM3Runtime runtime = NULL;
    JSValue imports_array = argv[1];
    uint32_t imports_array_length;
    JSValue imports_len_val = JS_GetPropertyStr(ctx, imports_array, "length");
    if (JS_ToUint32(ctx, &imports_array_length, imports_len_val)) {
        JS_FreeValue(ctx, imports_len_val);
        OPAQUE_EXCEPTION();
    }
    JS_FreeValue(ctx, imports_len_val);

    /* Memory import handling */
    if (instance->module->memoryImportInfo) {
        M3ImportInfo *import = instance->module->memoryImportInfo;
        JSValue matching_import = find_matching_import(ctx, import, imports_array, imports_array_length);
        if (JS_IsUndefined(matching_import)) {
            /* Throw error BEFORE freeing opaque — the finalizer frees
             * instance->module which invalidates import->moduleUtf8/fieldUtf8. */
            JS_ThrowTypeError(ctx, "Missing import memory \"%s.%s\"", import->moduleUtf8, import->fieldUtf8);
            JS_FreeValue(ctx, opaque);
            return JS_EXCEPTION;
        }
        JSValue v = JS_GetPropertyStr(ctx, matching_import, "val");
        qjs_wasm_memory_t *data = qjs_wasm_memory_get(ctx, v);
        if (!data || !data->mem || !data->mem->mallocated) {
            JS_ThrowTypeError(ctx, "Invalid memory import for \"%s.%s\"", import->moduleUtf8, import->fieldUtf8);
            JS_FreeValue(ctx, v);
            JS_FreeValue(ctx, matching_import);
            JS_FreeValue(ctx, opaque);
            return JS_EXCEPTION;
        }
        instance->memory = data->mem;
        runtime = data->runtime;
        M3Result link_r = m3_LinkMemory(instance->module, data->mem);
        if (link_r) {
            JS_FreeValue(ctx, v);
            JS_FreeValue(ctx, matching_import);
            JS_FreeValue(ctx, opaque);
            return nx_throw_wasm_error(ctx, "LinkError", link_r);
        }
        data->needs_free = false;
        instance->imported_memory = JS_DupValue(ctx, v);
        JS_FreeValue(ctx, v);
        JS_FreeValue(ctx, matching_import);
    }

    /* Table import handling */
    if (instance->module->tableImportInfo) {
        M3ImportInfo *import = instance->module->tableImportInfo;
        JSValue matching_import = find_matching_import(ctx, import, imports_array, imports_array_length);
        if (JS_IsUndefined(matching_import)) {
            JS_ThrowTypeError(ctx, "Missing import table \"%s.%s\"", import->moduleUtf8, import->fieldUtf8);
            JS_FreeValue(ctx, opaque);
            return JS_EXCEPTION;
        }
        JSValue v = JS_GetPropertyStr(ctx, matching_import, "val");
        qjs_wasm_table_t *data = qjs_wasm_table_get(ctx, v);
        if (!data || !data->table) {
            JS_ThrowTypeError(ctx, "Invalid table import for \"%s.%s\"", import->moduleUtf8, import->fieldUtf8);
            JS_FreeValue(ctx, v);
            JS_FreeValue(ctx, matching_import);
            JS_FreeValue(ctx, opaque);
            return JS_EXCEPTION;
        }
        M3Result r = m3_LinkTable(instance->module, data->table);
        if (r) {
            JS_FreeValue(ctx, v);
            JS_FreeValue(ctx, matching_import);
            JS_FreeValue(ctx, opaque);
            return nx_throw_wasm_error(ctx, "LinkError", r);
        }
        data->table_size = &instance->module->tableInfo.curSize;
        data->needs_free = false;
        instance->imported_table = JS_DupValue(ctx, v);
        JS_FreeValue(ctx, v);
        JS_FreeValue(ctx, matching_import);
    }

    /* Global imports */
    instance->imported_globals = js_mallocz(ctx, instance->module->numGlobals * sizeof(JSValue));
    if (!instance->imported_globals) {
        JS_FreeValue(ctx, opaque);
        JS_ThrowOutOfMemory(ctx);
        return JS_EXCEPTION;
    }
    instance->num_imported_globals = instance->module->numGlobals;
    for (size_t i = 0; i < instance->module->numGlobals; i++) {
        instance->imported_globals[i] = JS_UNDEFINED;
    }

    for (size_t i = 0; i < instance->module->numGlobals; i++) {
        IM3Global g = &instance->module->globals[i];
        if (g->imported) {
            JSValue matching_import = find_matching_import(ctx, &g->import, imports_array, imports_array_length);
            if (JS_IsUndefined(matching_import)) {
                JS_ThrowTypeError(ctx, "Missing import global \"%s.%s\"", g->import.moduleUtf8, g->import.fieldUtf8);
                JS_FreeValue(ctx, opaque);
                return JS_EXCEPTION;
            }
            JSValue v = JS_GetPropertyStr(ctx, matching_import, "val");
            JSValue initial_value = JS_GetPropertyStr(ctx, matching_import, "i");
            JS_FreeValue(ctx, matching_import);

            M3TaggedValue val;
            val.type = g->type;
            if (nx__wasm_towebassemblyvalue(ctx, initial_value, g->type, &val.value)) {
                JS_FreeValue(ctx, initial_value);
                JS_FreeValue(ctx, v);
                JS_FreeValue(ctx, opaque);
                return JS_EXCEPTION;
            }
            JS_FreeValue(ctx, initial_value);

            M3Result gr = m3_SetGlobal(g, &val);
            if (gr) {
                JS_FreeValue(ctx, v);
                JS_FreeValue(ctx, opaque);
                return nx_throw_wasm_error(ctx, "LinkError", gr);
            }
            if (g->name) {
                instance->imported_globals[i] = JS_DupValue(ctx, v);
            }
            JS_FreeValue(ctx, v);
        }
    }

    if (!runtime) {
        runtime = m3_NewRuntime(env, QJS_WASM_DEFAULT_STACK_SIZE, NULL);
        if (!runtime) {
            JS_FreeValue(ctx, opaque);
            JS_ThrowOutOfMemory(ctx);
            return JS_EXCEPTION;
        }
        runtime->memoryLimit = 0;
    }
    instance->runtime = runtime;

    r = m3_LoadModule(runtime, instance->module);
    if (r) {
        JS_FreeValue(ctx, opaque);
        return nx_throw_wasm_error(ctx, "LinkError", r);
    }

    r = m3_LinkLibC(instance->module);
    if (r) {
        JS_FreeValue(ctx, opaque);
        return nx_throw_wasm_error(ctx, "LinkError", r);
    }

    /* Function imports */
    for (size_t i = 0; i < instance->module->numFunctions; ++i) {
        IM3Function f = &instance->module->functions[i];
        if (f->import.moduleUtf8 && f->import.fieldUtf8) {
            JSValue matching_import = find_matching_import(ctx, &f->import, imports_array, imports_array_length);
            if (JS_IsUndefined(matching_import)) {
                JS_ThrowTypeError(ctx, "Missing import function \"%s.%s\"", f->import.moduleUtf8, f->import.fieldUtf8);
                JS_FreeValue(ctx, opaque);
                return JS_EXCEPTION;
            }

            JSValue kind_val = JS_GetPropertyStr(ctx, matching_import, "kind");
            const char *kind_str = !JS_IsUndefined(kind_val) ? JS_ToCString(ctx, kind_val) : NULL;
            JS_FreeValue(ctx, kind_val);
            if (!kind_str || strcmp(kind_str, "function") != 0) {
                JS_ThrowTypeError(ctx, "Import \"%s.%s\" has kind '%s', expected 'function'",
                         f->import.moduleUtf8, f->import.fieldUtf8, kind_str ? kind_str : "unknown");
                if (kind_str) JS_FreeCString(ctx, kind_str);
                JS_FreeValue(ctx, matching_import);
                JS_FreeValue(ctx, opaque);
                return JS_EXCEPTION;
            }
            JS_FreeCString(ctx, kind_str);

            JSValue v = JS_GetPropertyStr(ctx, matching_import, "val");
            if (JS_IsFunction(ctx, v)) {
                qjs_wasm_imported_func_t *js = js_malloc(ctx, sizeof(qjs_wasm_imported_func_t));
                if (!js) {
                    JS_FreeValue(ctx, v);
                    JS_FreeValue(ctx, matching_import);
                    JS_ThrowOutOfMemory(ctx);
                    JS_FreeValue(ctx, opaque);
                    return JS_EXCEPTION;
                }
                js->ctx = ctx;
                js->func = JS_DupValue(ctx, v);

                char sig[64];
                qjs_wasm_create_signature(f, sig, sizeof(sig));
                M3Result link_r = m3_LinkRawFunctionEx(
                    instance->module, f->import.moduleUtf8, f->import.fieldUtf8, sig, qjs_wasm_imported_func, js);
                if (link_r) {
                    JS_ThrowTypeError(ctx, "Failed to link function \"%s.%s\": %s",
                        f->import.moduleUtf8, f->import.fieldUtf8, link_r);
                    JS_FreeValue(ctx, v);
                    JS_FreeValue(ctx, matching_import);
                    JS_FreeValue(ctx, js->func);
                    js_free(ctx, js);
                    JS_FreeValue(ctx, opaque);
                    return JS_EXCEPTION;
                }

                qjs_wasm_imported_func_t **new_arr = js_realloc(
                    ctx, instance->imported_funcs,
                    (instance->num_imported_funcs + 1) * sizeof(qjs_wasm_imported_func_t*));
                if (!new_arr) {
                    JS_FreeValue(ctx, v);
                    JS_FreeValue(ctx, matching_import);
                    JS_ThrowOutOfMemory(ctx);
                    JS_FreeValue(ctx, opaque);
                    return JS_EXCEPTION;
                }
                instance->imported_funcs = new_arr;
                instance->imported_funcs[instance->num_imported_funcs++] = js;
            } else {
                JS_FreeValue(ctx, v);
                JS_FreeValue(ctx, matching_import);
                JS_FreeValue(ctx, opaque);
                JS_ThrowTypeError(ctx, "Import \"%s.%s\" is not a function", f->import.moduleUtf8, f->import.fieldUtf8);
                return JS_EXCEPTION;
            }
            JS_FreeValue(ctx, v);
            JS_FreeValue(ctx, matching_import);
        }
    }

    r = m3_CompileModule(instance->module);
    if (r) {
        JS_FreeValue(ctx, opaque);
        return nx_throw_wasm_error(ctx, "CompileError", r);
    }

    r = m3_RunStart(instance->module);
    if (r) {
        JS_FreeValue(ctx, opaque);
        return nx_throw_wasm_error(ctx, "StartError", r);
    }

    /* Build exports array */
    JSValue exports_array = JS_NewArray(ctx);
    size_t exports_index = 0;

    for (size_t i = 0; i < instance->module->numFunctions; ++i) {
        IM3Function f = &instance->module->functions[i];
        if (f->import.moduleUtf8 && f->import.fieldUtf8) continue;
        if (f->numNames == 0) continue;

        for (u16 j = 0; j < f->numNames && f->names[j]; ++j) {
            JSValue val = qjs_wasm_exported_func_new(ctx, f);
            if (JS_IsException(val)) INSTANCE_EXCEPTION();
            qjs_wasm_exported_func_t *efunc = qjs_wasm_exported_func_get(ctx, val);
            if (efunc) {
                efunc->instance = JS_DupValue(ctx, opaque);
            }
            JSValue item = JS_NewObject(ctx);
            JS_DefinePropertyValueStr(ctx, item, "kind", JS_NewString(ctx, "function"), JS_PROP_C_W_E);
            JS_DefinePropertyValueStr(ctx, item, "name", JS_NewString(ctx, f->names[j]), JS_PROP_C_W_E);
            JS_DefinePropertyValueStr(ctx, item, "val", val, JS_PROP_C_W_E);
            JS_DefinePropertyValueUint32(ctx, exports_array, exports_index++, item, JS_PROP_C_W_E);
        }
    }

    for (size_t i = 0; i < instance->module->numGlobals; i++) {
        const IM3Global g = &instance->module->globals[i];
        if (!g->name) continue;

        JSValue op;
        if (g->imported && instance->imported_globals && !JS_IsUndefined(instance->imported_globals[i])) {
            op = JS_DupValue(ctx, instance->imported_globals[i]);
        } else if (!g->imported) {
            op = qjs_wasm_new_global(ctx, JS_UNDEFINED, 0, NULL);
            if (JS_IsException(op)) INSTANCE_EXCEPTION();
            qjs_wasm_global_t *nx_g = qjs_wasm_global_get(ctx, op);
            if (!nx_g) {
                JS_FreeValue(ctx, op);
                INSTANCE_EXCEPTION();
            }
            nx_g->global = g;
        } else {
            continue;
        }

        JSValue item = JS_NewObject(ctx);
        JS_DefinePropertyValueStr(ctx, item, "kind", JS_NewString(ctx, "global"), JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, item, "name", JS_NewString(ctx, g->name), JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, item, "val", op, JS_PROP_C_W_E);
        JS_DefinePropertyValueUint32(ctx, exports_array, exports_index++, item, JS_PROP_C_W_E);
    }

    if (instance->module->memoryNameCount > 0 && instance->module->memoryNames[0]) {
        JSValue val;
        if (!JS_IsUndefined(instance->imported_memory)) {
            val = JS_DupValue(ctx, instance->imported_memory);
        } else {
            if (!instance->module->memory) INSTANCE_ERROR_THROW("WASM memory not initialized");
            val = qjs_wasm_memory_new_(ctx);
            if (JS_IsException(val)) INSTANCE_EXCEPTION();
            qjs_wasm_memory_t *data = qjs_wasm_memory_get(ctx, val);
            if (!data) {
                JS_FreeValue(ctx, val);
                INSTANCE_EXCEPTION();
            }
            data->mem = instance->module->memory;
            data->runtime = instance->runtime;
            data->needs_free = false;
        }
        JSValue item = JS_NewObject(ctx);
        JS_DefinePropertyValueStr(ctx, item, "kind", JS_NewString(ctx, "memory"), JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, item, "name", JS_NewString(ctx, instance->module->memoryNames[0]), JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, item, "val", val, JS_PROP_C_W_E);
        JS_DefinePropertyValueUint32(ctx, exports_array, exports_index++, item, JS_PROP_C_W_E);
    }

    if (instance->module->tableInfo.tableName) {
        JSValue val;
        if (!JS_IsUndefined(instance->imported_table)) {
            val = JS_DupValue(ctx, instance->imported_table);
        } else {
            IM3Table table = m3_GetTable(instance->module);
            if (!table) INSTANCE_ERROR_THROW("WASM table not initialized");
            val = qjs_wasm_table_new_(ctx);
            if (JS_IsException(val)) INSTANCE_EXCEPTION();
            qjs_wasm_table_t *data = qjs_wasm_table_get(ctx, val);
            if (!data) {
                JS_FreeValue(ctx, val);
                INSTANCE_EXCEPTION();
            }
            data->table = table;
            data->table_size = &instance->module->tableInfo.curSize;
            data->needs_free = false;
        }
        JSValue item = JS_NewObject(ctx);
        JS_DefinePropertyValueStr(ctx, item, "kind", JS_NewString(ctx, "table"), JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, item, "name", JS_NewString(ctx, instance->module->tableInfo.tableName), JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, item, "val", val, JS_PROP_C_W_E);
        JS_DefinePropertyValueUint32(ctx, exports_array, exports_index++, item, JS_PROP_C_W_E);
    }

    instance->loaded = true;
    JSValue rtn = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, rtn, 0, opaque);
    JS_SetPropertyUint32(ctx, rtn, 1, exports_array);
    return rtn;
}

/* --- Module imports/exports --- */

static JSValue qjs_wasm_module_imports(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    qjs_wasm_module_t *m = qjs_wasm_module_get(ctx, argv[0]);
    if (!m || !m->module) return JS_EXCEPTION;

    JSValue imports = JS_NewArray(ctx);
    if (JS_IsException(imports)) return imports;

    size_t index = 0;
    for (size_t i = 0; i < m->module->numFunctions; ++i) {
        IM3Function f = &m->module->functions[i];
        if (f->import.moduleUtf8 && f->import.fieldUtf8) {
            JSValue item = JS_NewObject(ctx);
            JS_DefinePropertyValueStr(ctx, item, "kind", JS_NewString(ctx, "function"), JS_PROP_C_W_E);
            JS_DefinePropertyValueStr(ctx, item, "module", JS_NewString(ctx, f->import.moduleUtf8), JS_PROP_C_W_E);
            JS_DefinePropertyValueStr(ctx, item, "name", JS_NewString(ctx, f->import.fieldUtf8), JS_PROP_C_W_E);
            JS_DefinePropertyValueUint32(ctx, imports, index++, item, JS_PROP_C_W_E);
        }
    }

    for (size_t i = 0; i < m->module->numGlobals; i++) {
        IM3Global g = &m->module->globals[i];
        if (g->imported && g->import.moduleUtf8 && g->import.fieldUtf8) {
            JSValue item = JS_NewObject(ctx);
            JS_DefinePropertyValueStr(ctx, item, "kind", JS_NewString(ctx, "global"), JS_PROP_C_W_E);
            JS_DefinePropertyValueStr(ctx, item, "module", JS_NewString(ctx, g->import.moduleUtf8), JS_PROP_C_W_E);
            JS_DefinePropertyValueStr(ctx, item, "name", JS_NewString(ctx, g->import.fieldUtf8), JS_PROP_C_W_E);
            JS_DefinePropertyValueUint32(ctx, imports, index++, item, JS_PROP_C_W_E);
        }
    }

    if (m->module->memoryImportInfo) {
        JSValue item = JS_NewObject(ctx);
        JS_DefinePropertyValueStr(ctx, item, "kind", JS_NewString(ctx, "memory"), JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, item, "module", JS_NewString(ctx, m->module->memoryImportInfo->moduleUtf8), JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, item, "name", JS_NewString(ctx, m->module->memoryImportInfo->fieldUtf8), JS_PROP_C_W_E);
        JS_DefinePropertyValueUint32(ctx, imports, index++, item, JS_PROP_C_W_E);
    }

    if (m->module->tableImportInfo) {
        JSValue item = JS_NewObject(ctx);
        JS_DefinePropertyValueStr(ctx, item, "kind", JS_NewString(ctx, "table"), JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, item, "module", JS_NewString(ctx, m->module->tableImportInfo->moduleUtf8), JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, item, "name", JS_NewString(ctx, m->module->tableImportInfo->fieldUtf8), JS_PROP_C_W_E);
        JS_DefinePropertyValueUint32(ctx, imports, index++, item, JS_PROP_C_W_E);
    }

    return imports;
}

static JSValue qjs_wasm_module_exports(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    qjs_wasm_module_t *m = qjs_wasm_module_get(ctx, argv[0]);
    if (!m || !m->module) return JS_EXCEPTION;

    JSValue exports = JS_NewArray(ctx);
    if (JS_IsException(exports)) return exports;

    size_t index = 0;
    for (size_t i = 0; i < m->module->numFunctions; ++i) {
        IM3Function f = &m->module->functions[i];
        for (u16 j = 0; j < f->numNames && f->names[j]; ++j) {
            JSValue item = JS_NewObject(ctx);
            JS_DefinePropertyValueStr(ctx, item, "kind", JS_NewString(ctx, "function"), JS_PROP_C_W_E);
            JS_DefinePropertyValueStr(ctx, item, "name", JS_NewString(ctx, f->names[j]), JS_PROP_C_W_E);
            JS_DefinePropertyValueUint32(ctx, exports, index++, item, JS_PROP_C_W_E);
        }
    }

    for (size_t i = 0; i < m->module->numGlobals; ++i) {
        IM3Global g = &m->module->globals[i];
        if (!g->imported && g->name) {
            JSValue item = JS_NewObject(ctx);
            JS_DefinePropertyValueStr(ctx, item, "kind", JS_NewString(ctx, "global"), JS_PROP_C_W_E);
            JS_DefinePropertyValueStr(ctx, item, "name", JS_NewString(ctx, g->name), JS_PROP_C_W_E);
            JS_DefinePropertyValueUint32(ctx, exports, index++, item, JS_PROP_C_W_E);
        }
    }

    if (!m->module->memoryImportInfo && m->module->memoryNameCount > 0 && m->module->memoryNames[0]) {
        JSValue item = JS_NewObject(ctx);
        JS_DefinePropertyValueStr(ctx, item, "kind", JS_NewString(ctx, "memory"), JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, item, "name", JS_NewString(ctx, m->module->memoryNames[0]), JS_PROP_C_W_E);
        JS_DefinePropertyValueUint32(ctx, exports, index++, item, JS_PROP_C_W_E);
    }

    if (m->module->tableInfo.tableName) {
        JSValue item = JS_NewObject(ctx);
        JS_DefinePropertyValueStr(ctx, item, "kind", JS_NewString(ctx, "table"), JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, item, "name", JS_NewString(ctx, m->module->tableInfo.tableName), JS_PROP_C_W_E);
        JS_DefinePropertyValueUint32(ctx, exports, index++, item, JS_PROP_C_W_E);
    }

    return exports;
}

/* --- Function call --- */

static JSValue qjs_wasm_call_func(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    qjs_wasm_exported_func_t *data = qjs_wasm_exported_func_get(ctx, argv[0]);
    if (!data) return JS_EXCEPTION;

    IM3Function func = data->function;
    if (!func) {
        return nx_throw_wasm_error(ctx, "RuntimeError", "Missing function reference");
    }

    M3Result r = m3Err_none;
    if (!func->compiled) {
        r = CompileFunction(func);
    }
    if (r) {
        return nx_throw_wasm_error(ctx, "RuntimeError", r);
    }

    uint32_t nargs = m3_GetArgCount(func);
    uint64_t *valbuff = NULL;
    const void **valptrs = NULL;

    if (nargs > 0) {
        if (nargs > QJS_WASM_MAX_ARGS) {
            return nx_throw_wasm_error(ctx, "RuntimeError", "Too many arguments");
        }
        valbuff = js_malloc(ctx, nargs * sizeof(uint64_t));
        valptrs = js_malloc(ctx, nargs * sizeof(void *));
        if (!valbuff || !valptrs) {
            js_free(ctx, valbuff);
            js_free(ctx, valptrs);
            JS_ThrowOutOfMemory(ctx);
            return JS_EXCEPTION;
        }
        memset(valbuff, 0, nargs * sizeof(uint64_t));
    } else {
        static uint64_t dummy_valbuff[1];
        static const void *dummy_valptrs[1];
        valbuff = dummy_valbuff;
        valptrs = dummy_valptrs;
    }

    for (uint32_t i = 0; i < nargs; i++) {
        valptrs[i] = &valbuff[i];
        M3ValueType type = m3_GetArgType(func, i);
        if (nx__wasm_towebassemblyvalue(ctx, argv[i + 1], type, &valbuff[i])) {
            if (nargs > 0) {
                js_free(ctx, valbuff);
                js_free(ctx, valptrs);
            }
            return JS_EXCEPTION;
        }
    }

    r = m3_Call(func, nargs, valptrs);
    if (nargs > 0) {
        js_free(ctx, valbuff);
        js_free(ctx, valptrs);
    }

    if (r) {
        if (r == qjs_wasm_js_error) {
            return JS_EXCEPTION;
        } else {
            return nx_throw_wasm_error(ctx, "RuntimeError", r);
        }
    }

    int ret_count = m3_GetRetCount(func);
    if (ret_count == 0) {
        return JS_UNDEFINED;
    }

    if (ret_count > QJS_WASM_MAX_RETS) {
        return nx_throw_wasm_error(ctx, "RuntimeError", "Too many return values");
    }

    uint64_t *retbuff = js_malloc(ctx, ret_count * sizeof(uint64_t));
    const void **retptrs = js_malloc(ctx, ret_count * sizeof(void *));
    if (!retbuff || !retptrs) {
        js_free(ctx, retbuff);
        js_free(ctx, retptrs);
        JS_ThrowOutOfMemory(ctx);
        return JS_EXCEPTION;
    }
    memset(retbuff, 0, ret_count * sizeof(uint64_t));

    for (int i = 0; i < ret_count; i++) {
        retptrs[i] = &retbuff[i];
    }

    r = m3_GetResults(func, ret_count, retptrs);
    if (r) {
        js_free(ctx, retbuff);
        js_free(ctx, retptrs);
        return nx_throw_wasm_error(ctx, "RuntimeError", r);
    }

    if (ret_count == 1) {
        JSValue ret = nx__wasm_tojsvalue(ctx, m3_GetRetType(func, 0), retptrs[0]);
        js_free(ctx, retbuff);
        js_free(ctx, retptrs);
        return ret;
    } else {
        JSValue rets = JS_NewArray(ctx);
        for (int i = 0; i < ret_count; i++) {
            JS_SetPropertyUint32(ctx, rets, i, nx__wasm_tojsvalue(ctx, m3_GetRetType(func, i), retptrs[i]));
        }
        js_free(ctx, retbuff);
        js_free(ctx, retptrs);
        return rets;
    }
}

/* --- Memory methods --- */

static JSValue qjs_wasm_memory_new(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    JSValue obj = qjs_wasm_memory_new_(ctx);
    if (JS_IsException(obj)) return JS_EXCEPTION;

    qjs_wasm_memory_t *data = qjs_wasm_memory_get(ctx, obj);
    if (!data) {
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }

    u32 initial;
    JSValue initial_val = JS_GetPropertyStr(ctx, argv[0], "initial");
    if (JS_ToUint32(ctx, &initial, initial_val)) {
        JS_FreeValue(ctx, initial_val);
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }
    JS_FreeValue(ctx, initial_val);

    u32 maxPages;
    JSValue max_val = JS_GetPropertyStr(ctx, argv[0], "maximum");
    if (JS_ToUint32(ctx, &maxPages, max_val)) {
        maxPages = 0;
    }
    JS_FreeValue(ctx, max_val);
    if (!maxPages) {
        maxPages = 65536;
    }

    JSValue shared_val = JS_GetPropertyStr(ctx, argv[0], "shared");
    data->is_shared = JS_ToBool(ctx, shared_val);
    JS_FreeValue(ctx, shared_val);
    if (data->is_shared == -1) {
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }

    IM3Environment env = jsrt_wasm3_get_env();
    IM3Runtime runtime = m3_NewRuntime(env, QJS_WASM_DEFAULT_STACK_SIZE, NULL);
    if (!runtime) {
        JS_ThrowOutOfMemory(ctx);
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }
    runtime->memoryLimit = 0;
    data->runtime = runtime;

    IM3Memory mem = NULL;
    M3Result r = m3_NewMemory(&mem, runtime, initial, maxPages);
    if (r) {
        m3_FreeRuntime(runtime);
        data->runtime = NULL;
        JS_FreeValue(ctx, obj);
        return nx_throw_wasm_error(ctx, "RuntimeError", r);
    }
    data->mem = mem;
    data->needs_free = true;

    return obj;
}

static JSValue qjs_wasm_memory_buffer_get(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    qjs_wasm_memory_t *data = qjs_wasm_memory_get(ctx, this_val);
    if (!data) return JS_EXCEPTION;

    IM3Memory mem = data->mem;
    if (!mem || !mem->mallocated) {
        JS_ThrowTypeError(ctx, "Memory not allocated");
        return JS_EXCEPTION;
    }

    uint32_t size;
    uint8_t *memory = m3_GetMemory(mem, &size, 0);
    if (!memory) {
        JS_ThrowTypeError(ctx, "Memory buffer not available");
        return JS_EXCEPTION;
    }

    if (!JS_IsUndefined(data->cached_buffer) && data->cached_buffer_len == size) {
        return JS_DupValue(ctx, data->cached_buffer);
    }

    if (!JS_IsUndefined(data->cached_buffer)) {
        JS_FreeValue(ctx, data->cached_buffer);
        data->cached_buffer = JS_UNDEFINED;
    }

    JSValue buf = JS_NewArrayBuffer(ctx, memory, size, NULL, NULL, data->is_shared);
    if (JS_IsException(buf)) return JS_EXCEPTION;

    data->cached_buffer = JS_DupValue(ctx, buf);
    data->cached_buffer_len = size;

    return buf;
}

static JSValue qjs_wasm_memory_grow(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    qjs_wasm_memory_t *data = qjs_wasm_memory_get(ctx, this_val);
    if (!data) return JS_EXCEPTION;

    IM3Memory memory = data->mem;
    if (!memory || !memory->mallocated) {
        JS_ThrowTypeError(ctx, "Memory not allocated");
        return JS_EXCEPTION;
    }

    i32 numPagesToGrow;
    if (JS_ToInt32(ctx, &numPagesToGrow, argv[0])) return JS_EXCEPTION;

    if (numPagesToGrow < 0) {
        JS_ThrowTypeError(ctx, "WebAssembly.Memory.grow(): Argument 0 must be non-negative");
        return JS_EXCEPTION;
    }

    JSValue prevSize = JS_NewUint32(ctx, memory->numPages);
    if (numPagesToGrow > 0) {
        u32 requiredPages = memory->numPages + numPagesToGrow;
        if (requiredPages > memory->maxPages) {
            return nx_throw_wasm_error(ctx, "RuntimeError", "Memory.grow would exceed maximum");
        }

        IM3Runtime runtime = data->runtime;
        if (!runtime) {
            return nx_throw_wasm_error(ctx, "RuntimeError", "Memory runtime not available");
        }

        M3Result r = m3_GrowMemory(memory, runtime, numPagesToGrow);
        if (r) return nx_throw_wasm_error(ctx, "RuntimeError", r);

        if (!JS_IsUndefined(data->cached_buffer)) {
            JS_FreeValue(ctx, data->cached_buffer);
            data->cached_buffer = JS_UNDEFINED;
            data->cached_buffer_len = 0;
        }
    }
    return prevSize;
}

/* --- Table methods --- */

static JSValue qjs_wasm_table_get_impl(JSContext *ctx, qjs_wasm_table_t *data, u32 index, bool throw_on_oob)
{
    if (!data->table_size || !data->table) {
        JS_ThrowTypeError(ctx, "Table not initialized");
        return JS_EXCEPTION;
    }
    u32 size = *data->table_size;
    if (index >= size) {
        if (throw_on_oob) {
            JS_ThrowRangeError(ctx, "WebAssembly.Table.get(): invalid index %u into funcref table of size %u", index, size);
        }
        return JS_NULL;
    }
    IM3Function func = data->table->funcs[index];
    if (!func) return JS_NULL;
    return qjs_wasm_exported_func_new(ctx, func);
}

static JSValue qjs_wasm_table_get_fn(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    qjs_wasm_table_t *data = qjs_wasm_table_get(ctx, this_val);
    if (!data) return JS_EXCEPTION;
    u32 index;
    if (JS_ToUint32(ctx, &index, argv[0])) return JS_EXCEPTION;
    return qjs_wasm_table_get_impl(ctx, data, index, true);
}

static JSValue qjs_wasm_table_get_wrapper(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    qjs_wasm_table_t *data = qjs_wasm_table_get(ctx, argv[0]);
    if (!data) return JS_EXCEPTION;
    u32 index;
    if (JS_ToUint32(ctx, &index, argv[1])) return JS_EXCEPTION;
    return qjs_wasm_table_get_impl(ctx, data, index, false);
}

static JSValue qjs_wasm_table_length_get(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    qjs_wasm_table_t *data = qjs_wasm_table_get(ctx, this_val);
    if (!data) return JS_EXCEPTION;
    if (!data->table_size) {
        JS_ThrowTypeError(ctx, "Table size not set");
        return JS_EXCEPTION;
    }
    return JS_NewUint32(ctx, *data->table_size);
}

static JSValue qjs_wasm_table_new(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    JSValue obj = qjs_wasm_table_new_(ctx);
    if (JS_IsException(obj)) return JS_EXCEPTION;

    qjs_wasm_table_t *data = qjs_wasm_table_get(ctx, obj);
    if (!data) return JS_EXCEPTION;

    JSValue descriptor = argv[0];
    JSValue element_type_val = JS_GetPropertyStr(ctx, descriptor, "element");
    const char *element_type = !JS_IsUndefined(element_type_val) ? JS_ToCString(ctx, element_type_val) : NULL;
    JS_FreeValue(ctx, element_type_val);

    if (!element_type || (strcmp(element_type, "anyfunc") != 0 && strcmp(element_type, "funcref") != 0)) {
        const char *type_str = element_type ? element_type : "unknown";
        JS_ThrowTypeError(ctx, "Unsupported table element type: %s", type_str);
        if (element_type) JS_FreeCString(ctx, element_type);
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }
    JS_FreeCString(ctx, element_type);

    u32 initial;
    if (JS_ToUint32(ctx, &initial, JS_GetPropertyStr(ctx, descriptor, "initial"))) {
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }

    u32 maximum;
    JSValue max_val = JS_GetPropertyStr(ctx, descriptor, "maximum");
    if (JS_IsUndefined(max_val)) {
        maximum = 100000;
    } else {
        if (JS_ToUint32(ctx, &maximum, max_val)) {
            JS_FreeValue(ctx, max_val);
            JS_FreeValue(ctx, obj);
            return JS_EXCEPTION;
        }
    }
    JS_FreeValue(ctx, max_val);

    M3TableElemType elem_type = kFuncRef;
    M3Result r = m3_NewTable(&data->table, elem_type, initial, maximum);
    if (r) {
        JS_FreeValue(ctx, obj);
        return nx_throw_wasm_error(ctx, "RuntimeError", r);
    }
    data->table_size = &data->table->info.curSize;
    data->needs_free = true;

    return obj;
}

static JSValue qjs_wasm_table_grow(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    qjs_wasm_table_t *data = qjs_wasm_table_get(ctx, this_val);
    if (!data) return JS_EXCEPTION;
    if (!data->table) {
        JS_ThrowTypeError(ctx, "Table not initialized");
        return JS_EXCEPTION;
    }

    i32 delta;
    if (JS_ToInt32(ctx, &delta, argv[0])) return JS_EXCEPTION;
    if (delta < 0) {
        JS_ThrowTypeError(ctx, "WebAssembly.Table.grow(): delta must be non-negative");
        return JS_EXCEPTION;
    }

    JSValue prevSize = JS_NewUint32(ctx, data->table->info.curSize);
    if (delta > 0) {
        M3Result r = m3_GrowTable(data->table, delta);
        if (r) {
            JS_FreeValue(ctx, prevSize);
            return nx_throw_wasm_error(ctx, "RuntimeError", r);
        }
    }
    return prevSize;
}

static JSValue qjs_wasm_table_set(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    qjs_wasm_table_t *data = qjs_wasm_table_get(ctx, this_val);
    if (!data) return JS_EXCEPTION;
    if (!data->table) {
        JS_ThrowTypeError(ctx, "Table not initialized");
        return JS_EXCEPTION;
    }

    u32 index;
    if (JS_ToUint32(ctx, &index, argv[0])) return JS_EXCEPTION;
    if (index >= data->table->info.curSize) {
        JS_ThrowRangeError(ctx, "WebAssembly.Table.set(): invalid index %u into funcref table of size %u", index, data->table->info.curSize);
        return JS_EXCEPTION;
    }

    JSValue func_val = argv[1];
    if (JS_IsNull(func_val) || JS_IsUndefined(func_val)) {
        data->table->funcs[index] = NULL;
    } else {
        qjs_wasm_exported_func_t *exported_func = qjs_wasm_exported_func_get(ctx, func_val);
        if (!exported_func) {
            JS_ThrowTypeError(ctx, "Table.set() only accepts WebAssembly.Function or null");
            return JS_EXCEPTION;
        }
        data->table->funcs[index] = exported_func->function;
    }
    return JS_UNDEFINED;
}

/* --- Init helpers --- */

static JSValue qjs_wasm_init_memory_class(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    JSValue proto = JS_GetPropertyStr(ctx, argv[0], "prototype");
    qjs_def_get(proto, "buffer", qjs_wasm_memory_buffer_get);
    qjs_def_func(proto, "grow", qjs_wasm_memory_grow, 1);
    JS_FreeValue(ctx, proto);
    return JS_UNDEFINED;
}

static JSValue qjs_wasm_init_table_class(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    JSValue proto = JS_GetPropertyStr(ctx, argv[0], "prototype");
    qjs_def_func(proto, "get", qjs_wasm_table_get_fn, 1);
    qjs_def_func(proto, "set", qjs_wasm_table_set, 2);
    qjs_def_func(proto, "grow", qjs_wasm_table_grow, 1);
    qjs_def_get(proto, "length", qjs_wasm_table_length_get);
    JS_FreeValue(ctx, proto);
    return JS_UNDEFINED;
}

static JSValue qjs_wasm_validate(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    IM3Environment env = jsrt_wasm3_get_env();
    jsrt_str_t view;
    if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &view))) {
        return JS_FALSE;
    }
    IM3Module module = NULL;
    M3Result r = m3_ParseModule(env, &module, (uint8_t *)view.start, view.length);
    if (r) return JS_FALSE;
    m3_FreeModule(module);
    return JS_TRUE;
}

/* Read a LEB128 unsigned integer from buf, advancing pos */
static uint32_t qjs_wasm_read_leb128(const uint8_t *buf, size_t size, size_t *pos)
{
    uint32_t result = 0;
    int shift = 0;
    while (*pos < size) {
        uint8_t byte = buf[(*pos)++];
        result |= (uint32_t)(byte & 0x7f) << shift;
        if (!(byte & 0x80)) break;
        shift += 7;
    }
    return result;
}

static JSValue qjs_wasm_module_custom_sections(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    qjs_wasm_module_t *m = qjs_wasm_module_get(ctx, argv[0]);
    if (!m) return JS_EXCEPTION;

    const char *section_name = JS_ToCString(ctx, argv[1]);
    if (!section_name) return JS_EXCEPTION;
    size_t section_name_len = strlen(section_name);

    /* wasm binary: 8-byte header, then sections */
    const uint8_t *data = m->data;
    size_t size = m->size;
    size_t pos = 8; /* skip magic + version */

    JSValue result = JS_NewArray(ctx);
    int count = 0;

    while (pos < size) {
        if (pos >= size) break;
        uint8_t section_id = data[pos++];
        size_t section_start = pos;
        uint32_t section_size = qjs_wasm_read_leb128(data, size, &pos);
        size_t section_end = pos + section_size;

        if (section_id == 0) {
            /* Custom section: name_len (LEB128) + name (UTF-8) + payload */
            size_t name_pos = pos;
            uint32_t name_len = qjs_wasm_read_leb128(data, size, &pos);
            if (pos + name_len <= section_end &&
                name_len == section_name_len &&
                memcmp(data + pos, section_name, name_len) == 0) {
                /* Name matches; payload is the bytes after the name */
                size_t payload_offset = pos + name_len;
                size_t payload_size = section_end - payload_offset;
                JSValue ab = JS_NewArrayBufferCopy(ctx, data + payload_offset, payload_size);
                JS_SetPropertyUint32(ctx, result, count++, ab);
            }
            pos = name_pos; /* restore to re-read for next section */
        }

        /* Move to next section */
        pos = section_end;
        (void)section_start;
    }

    JS_FreeCString(ctx, section_name);
    return result;
}

/* --- Init function list --- */

static const JSCFunctionListEntry init_function_list[] = {
    JS_CFUNC_DEF("wasmCallFunc", 1, qjs_wasm_call_func),
    JS_CFUNC_DEF("wasmMemNew", 1, qjs_wasm_memory_new),
    JS_CFUNC_DEF("wasmInitMemory", 1, qjs_wasm_init_memory_class),
    JS_CFUNC_DEF("wasmTableNew", 2, qjs_wasm_table_new),
    JS_CFUNC_DEF("wasmTableGet", 2, qjs_wasm_table_get_wrapper),
    JS_CFUNC_DEF("wasmInitTable", 1, qjs_wasm_init_table_class),
    JS_CFUNC_DEF("wasmNewModule", 1, qjs_wasm_new_module),
    JS_CFUNC_DEF("wasmNewInstance", 1, qjs_wasm_new_instance),
    JS_CFUNC_DEF("wasmNewGlobal", 1, qjs_wasm_new_global),
    JS_CFUNC_DEF("wasmModuleExports", 1, qjs_wasm_module_exports),
    JS_CFUNC_DEF("wasmModuleImports", 1, qjs_wasm_module_imports),
    JS_CFUNC_DEF("wasmModuleCustomSections", 2, qjs_wasm_module_custom_sections),
    JS_CFUNC_DEF("wasmGlobalGet", 1, qjs_wasm_global_value_get),
    JS_CFUNC_DEF("wasmGlobalSet", 1, qjs_wasm_global_value_set),
    JS_CFUNC_DEF("wasmValidate", 1, qjs_wasm_validate),
};

/* --- Class definitions --- */

static JSClassDef js_wasm_memory_class = {"WebAssembly.Memory", .finalizer = finalizer_wasm_memory, .gc_mark = gc_mark_wasm_memory};
static JSClassDef js_wasm_table_class = {"WebAssembly.Table", .finalizer = finalizer_wasm_table};
static JSClassDef js_wasm_func_class = {"WebAssembly.Function", .finalizer = finalizer_wasm_exported_func, .gc_mark = gc_mark_wasm_exported_func};
static JSClassDef js_wasm_module_class = {"WebAssembly.Module", .finalizer = finalizer_wasm_module, .gc_mark = gc_mark_wasm_module};
static JSClassDef js_wasm_global_class = {"WebAssembly.Global", .finalizer = finalizer_wasm_global};
static JSClassDef js_wasm_instance_class = {"WebAssembly.Instance", .finalizer = finalizer_wasm_instance, .gc_mark = gc_mark_wasm_instance};

/* --- wasm.js source (embedded) --- */

static const char* wasm_js_source =
"function bufferSourceToArrayBuffer(input){return input instanceof ArrayBuffer?input:input.buffer.slice(input.byteOffset,input.byteOffset+input.byteLength)}"
"function proto(o,c){Object.setPrototypeOf(o,c.prototype);return o}"
"function def(value,key){if(!key){key=value.name;if(!key){throw new Error('Name not specified');}}const isClass=key[0]===key[0].toUpperCase();if(isClass){Object.defineProperty(value.prototype||value,Symbol.toStringTag,{value:key,})}Object.defineProperty(globalThis,key,{value,writable:true,enumerable:!isClass,configurable:true,});return value}"
"class CompileError extends Error{constructor(message){super(message);Object.setPrototypeOf(this,CompileError.prototype)}}"
"class RuntimeError extends Error{constructor(message){super(message);Object.setPrototypeOf(this,RuntimeError.prototype)}}"
"class LinkError extends Error{constructor(message){super(message);Object.setPrototypeOf(this,LinkError.prototype)}}"
"Object.defineProperty(CompileError.prototype,'name',{value:'CompileError'});"
"Object.defineProperty(RuntimeError.prototype,'name',{value:'RuntimeError'});"
"Object.defineProperty(LinkError.prototype,'name',{value:'LinkError'});"
"function toWasmError(e){if(e&&e instanceof Error&&'wasmError'in e){switch(e.wasmError){case'CompileError':return new CompileError(e.message);case'LinkError':return new LinkError(e.message);case'RuntimeError':return new RuntimeError(e.message)}}return e}"
"const globalInternalsMap=new WeakMap();"
"class Global{constructor(descriptor,value){globalInternalsMap.set(this,{descriptor,value})}"
"get value(){const i=globalInternalsMap.get(this);return i.opaque?wasm.wasmGlobalGet(i.opaque):i.value}"
"set value(v){const i=globalInternalsMap.get(this);if(i.opaque){wasm.wasmGlobalSet(i.opaque,v)}else{i.value=v}}"
"valueOf(){return this.value}}"
"function bindGlobal(g,opaque=wasm.wasmNewGlobal()){const i=globalInternalsMap.get(g);if(!i)throw new Error('No internal state for Global');i.opaque=opaque;return opaque}"
"function unwrapImports(importObject={}){const result=[];for(const[moduleName,moduleImports]of Object.entries(importObject)){if(!moduleImports||typeof moduleImports!=='object')continue;for(const[name,v]of Object.entries(moduleImports)){let val;let initialValue;let kind;if(typeof v==='function'){kind='function';val=v}else if(v instanceof Global){kind='global';initialValue=v.value;val=bindGlobal(v)}else if(typeof v==='number'||typeof v==='bigint'){kind='global';initialValue=v;val=v}else if(v instanceof Memory){kind='memory';val=v}else if(v instanceof Table){kind='table';val=v}else{throw new LinkError('Unsupported import type for\"'+moduleName+'.'+name+'\"')}result.push({module:moduleName,name,kind,val,i:initialValue})}}return result}"
"function wrapExports(ex){const e=Object.create(null);for(const v of ex){if(v.kind==='function'){const fn=callFunc.bind(null,v.val);Object.defineProperty(fn,'name',{value:v.name});e[v.name]=fn}else if(v.kind==='global'){const g=new Global({value:v.value,mutable:v.mutable});bindGlobal(g,v.val);e[v.name]=g}else if(v.kind==='memory'){e[v.name]=proto(v.val,Memory)}else if(v.kind==='table'){e[v.name]=proto(v.val,Table)}else{throw new LinkError('Unsupported export type');}}return Object.freeze(e)}"
"const instanceInternalsMap=new WeakMap();"
"class Instance{constructor(moduleObject,importObject){const modInternal=moduleInternalsMap.get(moduleObject);if(!modInternal)throw new TypeError('Argument 0 must be a WebAssembly.Module');let opaque,exp;try{[opaque,exp]=wasm.wasmNewInstance(modInternal.opaque,unwrapImports(importObject),)}catch(err){throw toWasmError(err)}instanceInternalsMap.set(this,{module:moduleObject,opaque});this.exports=wrapExports(exp)}}"
"function callFunc(func,...args){try{return wasm.wasmCallFunc(func,...args)}catch(err){throw toWasmError(err);}}"
"class Memory{constructor(descriptor){return proto(wasm.wasmMemNew(descriptor),Memory)}}"
"wasm.wasmInitMemory(Memory);"
"const moduleInternalsMap=new WeakMap();"
"class Module{constructor(bytes){const buffer=bufferSourceToArrayBuffer(bytes);let opaque;try{opaque=wasm.wasmNewModule(buffer)}catch(err){throw toWasmError(err)}moduleInternalsMap.set(this,{buffer,opaque,})}"
"static customSections(moduleObject,sectionName){const i=moduleInternalsMap.get(moduleObject);if(!i)throw new TypeError('Argument 0 must be a WebAssembly.Module');if(typeof sectionName!=='string')throw new TypeError('Argument 1 must be a string');return wasm.wasmModuleCustomSections(i.opaque,sectionName)}"
"static exports(moduleObject){const i=moduleInternalsMap.get(moduleObject);if(!i)throw new TypeError('Argument 0 must be a WebAssembly.Module');return wasm.wasmModuleExports(i.opaque)}"
"static imports(moduleObject){const i=moduleInternalsMap.get(moduleObject);if(!i)throw new TypeError('Argument 0 must be a WebAssembly.Module');return wasm.wasmModuleImports(i.opaque)}}"
"Object.defineProperty(Module.prototype,Symbol.toStringTag,{value:'WebAssembly.Module'});"
"Object.defineProperty(Instance.prototype,Symbol.toStringTag,{value:'WebAssembly.Instance'});"
"Object.defineProperty(Memory.prototype,Symbol.toStringTag,{value:'WebAssembly.Memory'});"
"Object.defineProperty(Global.prototype,Symbol.toStringTag,{value:'WebAssembly.Global'});"
"class Table{constructor(descriptor,value){return proto(wasm.wasmTableNew(descriptor,value),Table)}}"
"Object.defineProperty(Table.prototype,Symbol.toStringTag,{value:'WebAssembly.Table'});"
"wasm.wasmInitTable(Table);"
"Object.defineProperty(Table.prototype,'get',{value:function(index){const fn=wasm.wasmTableGet(this,index);if(!fn)return null;return callFunc.bind(null,fn)},writable:true,configurable:true,enumerable:true,});"
"async function compile(bytes){return new Module(bytes)}"
"async function compileStreaming(source){const res=await source;if(!res.ok){}const buf=await res.arrayBuffer();return compile(buf)}"
"function instantiate(bytes,importObject){if(bytes instanceof Module){return new Instance(bytes,importObject)}return instantiateAsync(bytes,importObject)}"
"async function instantiateAsync(bytes,importObject){const m=await compile(bytes);const instance=new Instance(m,importObject);return{module:m,instance}}"
"async function instantiateStreaming(source,importObject){const m=await compileStreaming(source);const instance=await instantiate(m,importObject);return{module:m,instance}}"
"function validate(bytes){const buffer=bufferSourceToArrayBuffer(bytes);return wasm.wasmValidate(buffer)}"
"const WebAssembly={Module,Instance,Memory,Table,Global,CompileError,RuntimeError,LinkError,compile,compileStreaming,instantiate,instantiateStreaming,validate,};def(WebAssembly,'WebAssembly');"
;

/* --- Public API: Setup WebAssembly --- */

void JSRT_RuntimeSetupStdWebAssembly(JSRT_Runtime* rt) {
  JSRT_Debug("Setting up WebAssembly global object (wasm3)");

  // Initialize wasm3 runtime
  if (jsrt_wasm3_init() != 0) {
    JSRT_Debug("Failed to initialize wasm3 runtime");
    return;
  }

  JSContext* ctx = rt->ctx;
  JSRuntime* jsrt = JS_GetRuntime(ctx);

  // Register all WebAssembly classes
  JS_NewClassID(&js_wasm_memory_class_id);
  JS_NewClass(jsrt, js_wasm_memory_class_id, &js_wasm_memory_class);
  JS_NewClassID(&js_wasm_table_class_id);
  JS_NewClass(jsrt, js_wasm_table_class_id, &js_wasm_table_class);
  JS_NewClassID(&js_wasm_func_class_id);
  JS_NewClass(jsrt, js_wasm_func_class_id, &js_wasm_func_class);
  JS_NewClassID(&js_wasm_module_class_id);
  JS_NewClass(jsrt, js_wasm_module_class_id, &js_wasm_module_class);
  JS_NewClassID(&js_wasm_global_class_id);
  JS_NewClass(jsrt, js_wasm_global_class_id, &js_wasm_global_class);
  JS_NewClassID(&js_wasm_instance_class_id);
  JS_NewClass(jsrt, js_wasm_instance_class_id, &js_wasm_instance_class);

  // Create the native `wasm` object with C functions.
  //
  // This object is NOT exposed on globalThis (the non-standard `globalThis.wasm`
  // alias has been removed for spec compliance). Instead, the embedded wasm.js
  // source is wrapped in an IIFE `(function(wasm){ ... })` and invoked with
  // `wasm_obj` as the argument, so the native bindings are available to the
  // JS layer as a closure parameter without polluting the global scope.
  // Only the standard `globalThis.WebAssembly` is exported (by the `def()`
  // helper inside wasm.js).
  JSValue wasm_obj = JS_NewObjectProto(ctx, JS_NULL);
  JS_SetPropertyFunctionList(ctx, wasm_obj, init_function_list, countof(init_function_list));

  // Build "(function(wasm){ <wasm_js_source> })" so that every reference to
  // `wasm` inside wasm.js resolves to the IIFE parameter (a captured binding)
  // rather than a global lookup.
  static const char iife_prefix[] = "(function(wasm){";
  static const char iife_suffix[] = "})";
  size_t source_len = strlen(wasm_js_source);
  size_t wrapped_len = sizeof(iife_prefix) - 1 + source_len + sizeof(iife_suffix) - 1 + 1;
  char* wrapped_source = (char*)malloc(wrapped_len);
  if (!wrapped_source) {
    JS_FreeValue(ctx, wasm_obj);
    JSRT_Debug("Failed to allocate wrapped wasm.js source");
    return;
  }
  char* p = wrapped_source;
  memcpy(p, iife_prefix, sizeof(iife_prefix) - 1);
  p += sizeof(iife_prefix) - 1;
  memcpy(p, wasm_js_source, source_len);
  p += source_len;
  memcpy(p, iife_suffix, sizeof(iife_suffix) - 1);
  p += sizeof(iife_suffix) - 1;
  *p = '\0';

  // Evaluate the IIFE expression to obtain a function value.
  JSValue iife_fn = JS_Eval(ctx, wrapped_source, wrapped_len - 1, "<wasm.js>", JS_EVAL_TYPE_GLOBAL);
  free(wrapped_source);

  if (JS_IsException(iife_fn)) {
    JSRT_Debug("Failed to evaluate wasm.js IIFE");
    JSValue err = JS_GetException(ctx);
    if (!JS_IsNull(err) && !JS_IsUndefined(err)) {
      const char* str = JS_ToCString(ctx, err);
      if (str) {
        JSRT_Debug("wasm.js error: %s", str);
        JS_FreeCString(ctx, str);
      }
    }
    JS_FreeValue(ctx, err);
    JS_FreeValue(ctx, wasm_obj);
    return;
  }

  // Invoke the IIFE with the native `wasm` object. Closures created inside
  // (e.g. callFunc, Global accessors) capture `wasm` and keep wasm_obj alive
  // for the lifetime of the WebAssembly global, so it is safe to release our
  // own reference after the call returns.
  JSValue call_args[1] = {wasm_obj};
  JSValue result = JS_Call(ctx, iife_fn, JS_UNDEFINED, 1, call_args);
  JS_FreeValue(ctx, iife_fn);
  JS_FreeValue(ctx, wasm_obj);

  if (JS_IsException(result)) {
    JSRT_Debug("Failed to invoke wasm.js IIFE");
    JSValue err = JS_GetException(ctx);
    if (!JS_IsNull(err) && !JS_IsUndefined(err)) {
      const char* str = JS_ToCString(ctx, err);
      if (str) {
        JSRT_Debug("wasm.js error: %s", str);
        JS_FreeCString(ctx, str);
      }
    }
    JS_FreeValue(ctx, err);
  }
  JS_FreeValue(ctx, result);

  // The wasm.js IIFE created globalThis.WebAssembly via the `def()` helper.
  // No non-standard `wasm` global is left on globalThis.
}
