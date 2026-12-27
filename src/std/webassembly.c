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

/* --- Shared runtime ownership ---
 *
 * An instance that imports a Memory reuses the runtime that owns that memory
 * (wasm3 records the executing stack bound in the memory header), so several
 * instances can share one M3Runtime. Ownership is therefore reference counted:
 * the Memory object holds one reference and every importing instance holds
 * another, and the runtime is torn down when the last one goes away. Freeing it
 * per instance is what made two instances sharing a memory crash. */
typedef struct {
    IM3Runtime runtime;
    int refs;
} qjs_wasm3_runtime_ref_t;

static qjs_wasm3_runtime_ref_t *qjs_wasm3_runtime_ref_new(IM3Environment env)
{
    qjs_wasm3_runtime_ref_t *ref = (qjs_wasm3_runtime_ref_t *)calloc(1, sizeof(*ref));
    if (!ref) {
        return NULL;
    }
    ref->runtime = m3_NewRuntime(env, QJS_WASM_DEFAULT_STACK_SIZE, NULL);
    if (!ref->runtime) {
        free(ref);
        return NULL;
    }
    ref->runtime->memoryLimit = 0;
    ref->refs = 1;
    return ref;
}

static qjs_wasm3_runtime_ref_t *qjs_wasm3_runtime_ref_retain(qjs_wasm3_runtime_ref_t *ref)
{
    if (ref) {
        ref->refs++;
    }
    return ref;
}

static void qjs_wasm3_runtime_ref_release(qjs_wasm3_runtime_ref_t *ref)
{
    if (!ref) {
        return;
    }
    if (--ref->refs > 0) {
        return;
    }
    m3_FreeRuntime(ref->runtime);
    free(ref);
}

static const char *qjs_wasm_type_name(M3ValueType type)
{
    switch (type) {
        case c_m3Type_i64: return "i64";
        case c_m3Type_f32: return "f32";
        case c_m3Type_f64: return "f64";
        case c_m3Type_funcref: return "funcref";
        case c_m3Type_externref: return "externref";
        case c_m3Type_v128: return "v128";
        default: return "i32";
    }
}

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
            /* The JS API maps i64 to BigInt and nothing else: a Number must be
             * rejected rather than silently truncated. */
            if (!JS_IsBigInt(ctx, val)) {
                JS_ThrowTypeError(ctx, "i64 value must be a BigInt");
                return -1;
            }
            r = JS_ToBigInt64(ctx, (int64_t *)stack, val);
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
        case c_m3Type_i64:
            /* Always a BigInt, including values that happen to fit in an i32:
             * narrowing them to Number loses the type the module declared. */
            return JS_NewBigInt64(ctx, *(int64_t *)stack);
        case c_m3Type_f32: {
            float val = *(float *)stack;
            return JS_NewFloat64(ctx, (double)val);
        }
        case c_m3Type_f64: {
            double val = *(double *)stack;
            return JS_NewFloat64(ctx, val);
        }
        case c_m3Type_funcref:
        case c_m3Type_externref:
            return JS_UNDEFINED;
        case c_m3Type_v128: {
            /* WebAssembly JS API has no v128 representation; return undefined
             * rather than crashing on an unsupported type. */
            return JS_UNDEFINED;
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
        case c_m3Type_funcref: return 'r';
        case c_m3Type_externref: return 'e';
        case c_m3Type_v128: return 'V';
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
    qjs_wasm3_runtime_ref_t *rt_ref;
    bool needs_free;
    int is_shared;
    JSValue cached_buffer;
    size_t cached_buffer_len;
    void *cached_buffer_data;
} qjs_wasm_memory_t;

/* Detach the cached memory.buffer. wasm3 reallocates linear memory on growth,
 * so the ArrayBuffer handed out earlier may alias freed storage; detaching
 * makes stale views inert instead of dangling. */
static void qjs_wasm_memory_detach_cached(JSContext *ctx, qjs_wasm_memory_t *data)
{
    if (!JS_IsUndefined(data->cached_buffer)) {
        JS_DetachArrayBuffer(ctx, data->cached_buffer);
        JS_FreeValue(ctx, data->cached_buffer);
        data->cached_buffer = JS_UNDEFINED;
        data->cached_buffer_len = 0;
        data->cached_buffer_data = NULL;
    }
}

static void qjs_wasm_memory_sync_buffer(JSContext *ctx, qjs_wasm_memory_t *data)
{
    if (!data || !data->mem || !data->mem->mallocated || JS_IsUndefined(data->cached_buffer)) {
        return;
    }
    uint32_t size = 0;
    uint8_t *base = m3_GetMemory(data->mem, &size, 0);
    if ((void *)base != data->cached_buffer_data || (size_t)size != data->cached_buffer_len) {
        qjs_wasm_memory_detach_cached(ctx, data);
    }
}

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
        }
        qjs_wasm3_runtime_ref_release(data->rt_ref);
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
    data->cached_buffer_data = NULL;
    data->rt_ref = NULL;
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
    /* Snapshot of the size, used once the owning module (which table_size
     * points into) has been released. */
    u32 owned_size;
    bool needs_free;
    /* externref slots cannot live in wasm3's IM3Function array, so they are
     * kept in a parallel JSValue array sized like the wasm3 table. */
    bool is_externref;
    JSValue *values;
    uint32_t values_len;
} qjs_wasm_table_t;

static bool qjs_wasm_table_ensure_values(JSContext *ctx, qjs_wasm_table_t *data,
                                         uint32_t n, JSValueConst fill)
{
    if (!data->is_externref || data->values_len >= n) {
        return true;
    }
    JSValue *nv = js_realloc(ctx, data->values, (size_t)n * sizeof(JSValue));
    if (!nv) {
        JS_ThrowOutOfMemory(ctx);
        return false;
    }
    data->values = nv;
    for (uint32_t i = data->values_len; i < n; i++) {
        data->values[i] = JS_DupValue(ctx, fill);
    }
    data->values_len = n;
    return true;
}

/* Repoint table_size before the module that owns tableInfo is freed, so
 * length/get/set/grow keep working on a table object that outlives its
 * instance. m3_FreeModule only detaches an exported or imported table
 * (mod = NULL) and leaves its M3Table and element array alive, so the table's
 * own info.curSize stays live and is what grow() updates. */
static void qjs_wasm_table_detach_size(qjs_wasm_table_t *data)
{
    if (!data) {
        return;
    }
    if (data->table) {
        data->owned_size = data->table->info.curSize;
        data->table_size = &data->table->info.curSize;
    } else if (data->table_size && data->table_size != &data->owned_size) {
        data->owned_size = *data->table_size;
        data->table_size = &data->owned_size;
    }
}

static void qjs_wasm_table_release_values(JSRuntime *rt, qjs_wasm_table_t *data)
{
    if (data->values) {
        for (uint32_t i = 0; i < data->values_len; i++) {
            JS_FreeValueRT(rt, data->values[i]);
        }
        js_free_rt(rt, data->values);
        data->values = NULL;
        data->values_len = 0;
    }
}

static qjs_wasm_table_t *qjs_wasm_table_get(JSContext *ctx, JSValueConst obj)
{
    return JS_GetOpaque2(ctx, obj, js_wasm_table_class_id);
}

static void finalizer_wasm_table(JSRuntime *rt, JSValue val)
{
    qjs_wasm_table_t *data = JS_GetOpaque(val, js_wasm_table_class_id);
    if (data) {
        qjs_wasm_table_release_values(rt, data);
        if (data->needs_free && data->table) {
            m3_FreeTable(data->table);
        }
        js_free_rt(rt, data);
    }
}

static void gc_mark_wasm_table(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func)
{
    qjs_wasm_table_t *data = JS_GetOpaque(val, js_wasm_table_class_id);
    if (data && data->values) {
        for (uint32_t i = 0; i < data->values_len; i++) {
            JS_MarkValue(rt, data->values[i], mark_func);
        }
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

static JSValue qjs_wasm_table_kind(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    qjs_wasm_table_t *data = qjs_wasm_table_get(ctx, argv[0]);
    if (!data) return JS_EXCEPTION;
    return JS_NewInt32(ctx, data->is_externref ? 1 : 0);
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
    /* An imported global is shared between JS and every importing instance, so
     * the JS-visible value is canonical and pushed into / pulled from the
     * module's own M3Global around each wasm call. */
    bool imported;
    bool has_canonical;
    bool is_mutable;
    bool is_mutable_set;
    M3TaggedValue canonical;
    /* Every module global bound to this JS Global. One JS Global can be
     * imported by several instances, and each has its own M3Global; a single
     * pointer would let the last instantiation win and make writes invisible
     * to the earlier instances. */
    IM3Global *bindings;
    size_t num_bindings;
    size_t bindings_capacity;
} qjs_wasm_global_t;

static void qjs_wasm_global_bind(qjs_wasm_global_t *g, IM3Global module_global)
{
    if (!g || !module_global) {
        return;
    }
    for (size_t i = 0; i < g->num_bindings; i++) {
        if (g->bindings[i] == module_global) {
            return;
        }
    }
    if (g->num_bindings == g->bindings_capacity) {
        size_t cap = g->bindings_capacity ? g->bindings_capacity * 2 : 2;
        IM3Global *nb = (IM3Global *)realloc(g->bindings, cap * sizeof(IM3Global));
        if (!nb) {
            return;
        }
        g->bindings = nb;
        g->bindings_capacity = cap;
    }
    g->bindings[g->num_bindings++] = module_global;
}

static void qjs_wasm_global_unbind_all(qjs_wasm_global_t *g)
{
    if (g) {
        free(g->bindings);
        g->bindings = NULL;
        g->num_bindings = 0;
        g->bindings_capacity = 0;
    }
}

/* Drop one module global from the binding list when its module goes away. */
static void qjs_wasm_global_unbind(qjs_wasm_global_t *g, IM3Global module_global)
{
    if (!g || !g->bindings) {
        return;
    }
    for (size_t i = 0; i < g->num_bindings; i++) {
        if (g->bindings[i] == module_global) {
            g->bindings[i] = g->bindings[--g->num_bindings];
            return;
        }
    }
}

static qjs_wasm_global_t *qjs_wasm_global_get(JSContext *ctx, JSValueConst obj)
{
    return JS_GetOpaque2(ctx, obj, js_wasm_global_class_id);
}

static void finalizer_wasm_global(JSRuntime *rt, JSValue val)
{
    qjs_wasm_global_t *g = JS_GetOpaque(val, js_wasm_global_class_id);
    if (g) {
        g->global = NULL;
        qjs_wasm_global_unbind_all(g);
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
    g->imported = false;
    g->has_canonical = false;
    g->is_mutable = false;
    g->is_mutable_set = false;
    g->bindings = NULL;
    g->num_bindings = 0;
    g->bindings_capacity = 0;
    return obj;
}

static JSValue qjs_wasm_global_value_get(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    qjs_wasm_global_t *g = qjs_wasm_global_get(ctx, argv[0]);
    if (!g) return JS_EXCEPTION;

    if (g->imported && g->has_canonical) {
        return nx__wasm_tojsvalue(ctx, g->canonical.type, &g->canonical.value);
    }

    if (g->has_canonical) {
        return nx__wasm_tojsvalue(ctx, g->canonical.type, &g->canonical.value);
    }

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
    if (!global && !g->has_canonical) {
        return JS_ThrowTypeError(ctx, "Global not defined");
    }

    if (g->is_mutable_set && !g->is_mutable) {
        return JS_ThrowTypeError(ctx, "Cannot set value of an immutable global");
    }
    if (global && !global->isMutable) {
        return JS_ThrowTypeError(ctx, "Cannot set value of an immutable global");
    }

    M3TaggedValue val;
    val.type = g->has_canonical ? g->canonical.type : global->type;
    if (nx__wasm_towebassemblyvalue(ctx, argv[1], val.type, &val.value))
        return JS_EXCEPTION;

    /* Canonical value plus every bound module global, so a write through the
     * JS Global survives instance GC and is seen by all live importers. */
    g->canonical = val;
    g->has_canonical = true;
    for (size_t k = 0; k < g->num_bindings; k++) {
        m3_SetGlobal(g->bindings[k], &val);
    }
    if (global && g->num_bindings == 0) {
        M3Result r = m3_SetGlobal(global, &val);
        if (r) {
            return nx_throw_wasm_error(ctx, "LinkError", r);
        }
    }
    return JS_UNDEFINED;
}

/* --- Instance class --- */

typedef struct {
    JSContext *ctx;
    JSValue func;
} qjs_wasm_imported_func_t;

typedef struct {
    qjs_wasm3_runtime_ref_t *rt_ref;
    IM3Module module;
    IM3Memory memory;
    bool loaded;
    qjs_wasm_imported_func_t **imported_funcs;
    size_t num_imported_funcs;
    JSValue imported_memory;
    JSValue imported_table;
    JSValue *imported_globals;
    size_t num_imported_globals;
    /* JS objects pointing into this instance's module; they must be unbound
     * before the module is released. */
    JSValue *bound_globals;
    size_t num_bound_globals;
    JSValue exported_memory;
    JSValue exported_table;
} qjs_wasm_instance_t;

static qjs_wasm_instance_t *qjs_wasm_instance_get(JSContext *ctx, JSValueConst obj)
{
    return JS_GetOpaque2(ctx, obj, js_wasm_instance_class_id);
}

static bool qjs_wasm_instance_track_global(JSContext *ctx, qjs_wasm_instance_t *i, JSValueConst obj)
{
    JSValue *arr = js_realloc(ctx, i->bound_globals, (i->num_bound_globals + 1) * sizeof(JSValue));
    if (!arr) {
        return false;
    }
    i->bound_globals = arr;
    i->bound_globals[i->num_bound_globals++] = JS_DupValue(ctx, obj);
    return true;
}

/* Imported globals are shared: push the canonical JS value into the module
 * before running wasm and pull the module's value back afterwards. */
static void qjs_wasm_sync_globals_to_module(qjs_wasm_instance_t *i)
{
    if (!i->imported_globals) {
        return;
    }
    for (size_t k = 0; k < i->num_imported_globals; k++) {
        if (JS_IsUndefined(i->imported_globals[k])) continue;
        qjs_wasm_global_t *g = JS_GetOpaque(i->imported_globals[k], js_wasm_global_class_id);
        if (!g || !g->imported || !g->has_canonical) continue;
        for (size_t b = 0; b < g->num_bindings; b++) {
            m3_SetGlobal(g->bindings[b], &g->canonical);
        }
    }
}

static void qjs_wasm_sync_globals_from_module(qjs_wasm_instance_t *i)
{
    if (!i->imported_globals || !i->module) {
        return;
    }
    for (size_t k = 0; k < i->num_imported_globals && k < i->module->numGlobals; k++) {
        if (JS_IsUndefined(i->imported_globals[k])) continue;
        qjs_wasm_global_t *g = JS_GetOpaque(i->imported_globals[k], js_wasm_global_class_id);
        if (!g || !g->imported || !g->has_canonical) continue;
        /* A JS Global can be imported by several instances. Read THIS instance's
         * own module global instead of g->global (which the last instantiation
         * would have overwritten), then propagate the new canonical value to
         * all other bindings. */
        IM3Global own = &i->module->globals[k];
        M3TaggedValue val;
        if (!m3_GetGlobal(own, &val)) {
            g->canonical = val;
            for (size_t b = 0; b < g->num_bindings; b++) {
                if (g->bindings[b] != own) {
                    m3_SetGlobal(g->bindings[b], &val);
                }
            }
        }
    }
}

static void qjs_wasm_sync_instance_buffers(JSContext *ctx, qjs_wasm_instance_t *i)
{
    if (!JS_IsUndefined(i->imported_memory)) {
        qjs_wasm_memory_sync_buffer(ctx, JS_GetOpaque(i->imported_memory, js_wasm_memory_class_id));
    }
    if (!JS_IsUndefined(i->exported_memory)) {
        qjs_wasm_memory_sync_buffer(ctx, JS_GetOpaque(i->exported_memory, js_wasm_memory_class_id));
    }
}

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
        /* Unbind every JS object that points into this module before the
         * module (and its globals and table info) is released. */
        if (i->bound_globals) {
            for (size_t j = 0; j < i->num_bound_globals; j++) {
                qjs_wasm_global_t *g = JS_GetOpaque(i->bound_globals[j], js_wasm_global_class_id);
                if (g && i->module) {
                    /* Drop only the module globals belonging to THIS instance;
                     * the same JS Global may still be bound to other live
                     * instances. Keep g->canonical so the JS Global remains
                     * readable after all instances are gone. */
                    for (size_t k = 0; k < i->module->numGlobals; k++) {
                        IM3Global own = &i->module->globals[k];
                        for (size_t b = 0; b < g->num_bindings; b++) {
                            if (g->bindings[b] == own) {
                                qjs_wasm_global_unbind(g, own);
                                if (g->global == own) g->global = NULL;
                                b = g->num_bindings;
                                break;
                            }
                        }
                    }
                }
                JS_FreeValueRT(rt, i->bound_globals[j]);
            }
            js_free_rt(rt, i->bound_globals);
        }
        /* Table objects may outlive the instance, so keep them usable: wasm3
         * leaves an exported/imported table's element array and M3Table struct
         * alive when the module is freed, only the tableInfo they pointed into
         * goes away. Snapshot the size before that happens. */
        if (!JS_IsUndefined(i->exported_table)) {
            qjs_wasm_table_detach_size(JS_GetOpaque(i->exported_table, js_wasm_table_class_id));
            JS_FreeValueRT(rt, i->exported_table);
        }
        if (!JS_IsUndefined(i->imported_table)) {
            qjs_wasm_table_detach_size(JS_GetOpaque(i->imported_table, js_wasm_table_class_id));
        }
        if (!JS_IsUndefined(i->exported_memory)) {
            JS_FreeValueRT(rt, i->exported_memory);
        }
        if (i->module) {
            if (i->module->runtime) {
                m3_UnloadModule(i->module);
            }
            m3_FreeModule(i->module);
            i->module = NULL;
        }
        qjs_wasm3_runtime_ref_release(i->rt_ref);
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
    if (i->bound_globals) {
        for (size_t j = 0; j < i->num_bound_globals; j++) {
            JS_MarkValue(rt, i->bound_globals[j], mark_func);
        }
    }
    if (!JS_IsUndefined(i->exported_memory)) {
        JS_MarkValue(rt, i->exported_memory, mark_func);
    }
    if (!JS_IsUndefined(i->exported_table)) {
        JS_MarkValue(rt, i->exported_table, mark_func);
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
    instance->exported_memory = JS_UNDEFINED;
    instance->exported_table = JS_UNDEFINED;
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

    qjs_wasm3_runtime_ref_t *rt_ref = NULL;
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
        /* Share the memory's runtime; ownership stays reference counted. */
        rt_ref = qjs_wasm3_runtime_ref_retain(data->rt_ref);
        if (!rt_ref) {
            JS_ThrowTypeError(ctx, "Invalid memory import for \"%s.%s\"", import->moduleUtf8, import->fieldUtf8);
            JS_FreeValue(ctx, v);
            JS_FreeValue(ctx, matching_import);
            JS_FreeValue(ctx, opaque);
            return JS_EXCEPTION;
        }
        M3Result link_r = m3_LinkMemory(instance->module, data->mem);
        if (link_r) {
            JS_FreeValue(ctx, v);
            JS_FreeValue(ctx, matching_import);
            JS_FreeValue(ctx, opaque);
            return nx_throw_wasm_error(ctx, "LinkError", link_r);
        }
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
        data->is_externref = (data->table->info.elemTy == kExternRef);
        if (data->is_externref &&
            !qjs_wasm_table_ensure_values(ctx, data, *data->table_size, JS_NULL)) {
            JS_FreeValue(ctx, v);
            JS_FreeValue(ctx, matching_import);
            JS_FreeValue(ctx, opaque);
            return JS_EXCEPTION;
        }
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
            /* Bind the JS Global to this module's global so writes on either
             * side are visible to the other. */
            qjs_wasm_global_t *bound = JS_IsObject(v) ? JS_GetOpaque(v, js_wasm_global_class_id) : NULL;
            if (bound) {
                /* Imported globals use the canonical JS value, so do not let
                 * g->global point at whichever instance was created last. */
                qjs_wasm_global_bind(bound, g);
                bound->imported = true;
                bound->is_mutable = g->isMutable;
                bound->is_mutable_set = true;
                bound->canonical = val;
                bound->has_canonical = true;
                if (!qjs_wasm_instance_track_global(ctx, instance, v)) {
                    JS_FreeValue(ctx, v);
                    JS_FreeValue(ctx, opaque);
                    return JS_ThrowOutOfMemory(ctx);
                }
            }
            if (bound || g->name) {
                instance->imported_globals[i] = JS_DupValue(ctx, v);
            }
            JS_FreeValue(ctx, v);
        }
    }

    if (!rt_ref) {
        rt_ref = qjs_wasm3_runtime_ref_new(env);
        if (!rt_ref) {
            JS_FreeValue(ctx, opaque);
            JS_ThrowOutOfMemory(ctx);
            return JS_EXCEPTION;
        }
    }
    instance->rt_ref = rt_ref;

    r = m3_LoadModule(rt_ref->runtime, instance->module);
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
                    JS_FreeValue(ctx, js->func);
                    js_free(ctx, js);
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

    qjs_wasm_sync_globals_to_module(instance);
    r = m3_RunStart(instance->module);
    qjs_wasm_sync_globals_from_module(instance);
    qjs_wasm_sync_instance_buffers(ctx, instance);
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
            M3TaggedValue init_val;
            if (!m3_GetGlobal(g, &init_val)) {
                nx_g->canonical = init_val;
                nx_g->has_canonical = true;
            }
        } else {
            continue;
        }

        if (!g->imported) {
            qjs_wasm_global_t *nx_g = qjs_wasm_global_get(ctx, op);
            if (nx_g) {
                nx_g->is_mutable = g->isMutable;
                nx_g->is_mutable_set = true;
                qjs_wasm_global_bind(nx_g, g);
                if (!qjs_wasm_instance_track_global(ctx, instance, op)) {
                    JS_FreeValue(ctx, op);
                    INSTANCE_EXCEPTION();
                }
            }
        }
        JSValue item = JS_NewObject(ctx);
        JS_DefinePropertyValueStr(ctx, item, "kind", JS_NewString(ctx, "global"), JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, item, "name", JS_NewString(ctx, g->name), JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, item, "type", JS_NewString(ctx, qjs_wasm_type_name((M3ValueType)g->type)), JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, item, "mutable", JS_NewBool(ctx, g->isMutable), JS_PROP_C_W_E);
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
            data->rt_ref = qjs_wasm3_runtime_ref_retain(instance->rt_ref);
            data->needs_free = false;
            instance->exported_memory = JS_DupValue(ctx, val);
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
            data->is_externref = (table->info.elemTy == kExternRef);
            if (data->is_externref &&
                !qjs_wasm_table_ensure_values(ctx, data, *data->table_size, JS_NULL)) {
                JS_FreeValue(ctx, val);
                INSTANCE_EXCEPTION();
            }
            instance->exported_table = JS_DupValue(ctx, val);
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

    qjs_wasm_instance_t *inst = qjs_wasm_instance_get(ctx, data->instance);
    if (inst) {
        qjs_wasm_sync_globals_to_module(inst);
    }
    r = m3_Call(func, nargs, valptrs);
    if (inst) {
        qjs_wasm_sync_globals_from_module(inst);
        qjs_wasm_sync_instance_buffers(ctx, inst);
    }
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
    qjs_wasm3_runtime_ref_t *rt_ref = qjs_wasm3_runtime_ref_new(env);
    if (!rt_ref) {
        JS_ThrowOutOfMemory(ctx);
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }
    data->rt_ref = rt_ref;

    IM3Memory mem = NULL;
    M3Result r = m3_NewMemory(&mem, rt_ref->runtime, initial, maxPages);
    if (r) {
        qjs_wasm3_runtime_ref_release(rt_ref);
        data->rt_ref = NULL;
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

    if (!JS_IsUndefined(data->cached_buffer) && data->cached_buffer_len == size &&
        data->cached_buffer_data == (void *)memory) {
        return JS_DupValue(ctx, data->cached_buffer);
    }

    if (!JS_IsUndefined(data->cached_buffer)) {
        JS_FreeValue(ctx, data->cached_buffer);
        data->cached_buffer = JS_UNDEFINED;
        data->cached_buffer_len = 0;
        data->cached_buffer_data = NULL;
    }

    JSValue buf = JS_NewArrayBuffer(ctx, memory, size, NULL, NULL, data->is_shared);
    if (JS_IsException(buf)) return JS_EXCEPTION;

    data->cached_buffer = JS_DupValue(ctx, buf);
    data->cached_buffer_len = size;
    data->cached_buffer_data = (void *)memory;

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
        u64 totalPages = (u64)memory->numPages + (u64)numPagesToGrow;
        if (totalPages > memory->maxPages || totalPages > UINT32_MAX) {
            return nx_throw_wasm_error(ctx, "RuntimeError", "Memory.grow would exceed maximum");
        }

        if (!data->rt_ref || !data->rt_ref->runtime) {
            return nx_throw_wasm_error(ctx, "RuntimeError", "Memory runtime not available");
        }

        M3Result r = m3_GrowMemory(memory, data->rt_ref->runtime, numPagesToGrow);
        if (r) return nx_throw_wasm_error(ctx, "RuntimeError", r);
    }
    /* A successful grow detaches the old buffer, delta == 0 included. */
    qjs_wasm_memory_detach_cached(ctx, data);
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
            JS_ThrowRangeError(ctx, "WebAssembly.Table.get(): invalid index %u into table of size %u", index, size);
            return JS_EXCEPTION;
        }
        return JS_NULL;
    }
    if (data->is_externref) {
        if (!data->values || index >= data->values_len) return JS_NULL;
        return JS_DupValue(ctx, data->values[index]);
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
    return qjs_wasm_table_get_impl(ctx, data, index, true);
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

    bool is_externref = element_type && strcmp(element_type, "externref") == 0;
    if (!element_type || (!is_externref && strcmp(element_type, "anyfunc") != 0 &&
                          strcmp(element_type, "funcref") != 0)) {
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

    M3TableElemType elem_type = is_externref ? kExternRef : kFuncRef;
    M3Result r = m3_NewTable(&data->table, elem_type, initial, maximum);
    if (r) {
        JS_FreeValue(ctx, obj);
        return nx_throw_wasm_error(ctx, "RuntimeError", r);
    }
    data->table_size = &data->table->info.curSize;
    data->needs_free = true;
    data->is_externref = is_externref;
    if (is_externref) {
        JSValue fill = (argc > 1 && !JS_IsUndefined(argv[1])) ? argv[1] : JS_NULL;
        if (!qjs_wasm_table_ensure_values(ctx, data, initial, fill)) {
            JS_FreeValue(ctx, obj);
            return JS_EXCEPTION;
        }
    }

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
        u64 total = (u64)data->table->info.curSize + (u64)delta;
        if (total > data->table->info.maxSize || total > UINT32_MAX) {
            JS_FreeValue(ctx, prevSize);
            return nx_throw_wasm_error(ctx, "RuntimeError", "Table.grow would exceed maximum");
        }
        M3Result r = m3_GrowTable(data->table, delta);
        if (r) {
            JS_FreeValue(ctx, prevSize);
            return nx_throw_wasm_error(ctx, "RuntimeError", r);
        }
        if (data->is_externref) {
            JSValue fill = (argc > 1 && !JS_IsUndefined(argv[1])) ? argv[1] : JS_NULL;
            if (!qjs_wasm_table_ensure_values(ctx, data, data->table->info.curSize, fill)) {
                JS_FreeValue(ctx, prevSize);
                return JS_EXCEPTION;
            }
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
    u32 size = data->table_size ? *data->table_size : data->table->info.curSize;
    if (index >= size) {
        JS_ThrowRangeError(ctx, "WebAssembly.Table.set(): invalid index %u into table of size %u", index, size);
        return JS_EXCEPTION;
    }

    if (data->is_externref) {
        if (!qjs_wasm_table_ensure_values(ctx, data, size, JS_NULL)) {
            return JS_EXCEPTION;
        }
        JS_FreeValue(ctx, data->values[index]);
        data->values[index] = JS_DupValue(ctx, argv[1]);
        return JS_UNDEFINED;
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
    JS_CFUNC_DEF("wasmTableKind", 1, qjs_wasm_table_kind),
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
static JSClassDef js_wasm_table_class = {"WebAssembly.Table", .finalizer = finalizer_wasm_table, .gc_mark = gc_mark_wasm_table};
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
"class Global{constructor(descriptor,value){if(typeof descriptor!=='object'||descriptor===null)throw new TypeError('WebAssembly.Global(): Argument 0 must be a global descriptor');const type=descriptor.value;if(type!=='i32'&&type!=='i64'&&type!=='f32'&&type!=='f64')throw new TypeError('WebAssembly.Global(): Invalid value type');const mutable=Boolean(descriptor.mutable);let v=value===undefined?(type==='i64'?0n:0):value;if(type==='i64'){if(typeof v!=='bigint')throw new TypeError('WebAssembly.Global(): i64 value must be a BigInt')}else{if(typeof v==='bigint')throw new TypeError('WebAssembly.Global(): value must be a Number');v=Number(v)}globalInternalsMap.set(this,{descriptor,type,mutable,value:v,opaque:null})}"
"get value(){const i=globalInternalsMap.get(this);return i.opaque?wasm.wasmGlobalGet(i.opaque):i.value}"
"set value(v){const i=globalInternalsMap.get(this);if(!i.mutable)throw new TypeError('WebAssembly.Global.set(): Cannot set value of an immutable global');if(i.type==='i64'){if(typeof v!=='bigint')throw new TypeError('WebAssembly.Global.set(): i64 value must be a BigInt')}else{if(typeof v==='bigint')throw new TypeError('WebAssembly.Global.set(): value must be a Number');v=Number(v)}if(i.opaque){wasm.wasmGlobalSet(i.opaque,v)}else{i.value=v}}"
"valueOf(){return this.value}}"
"function bindGlobal(g,opaque){const i=globalInternalsMap.get(g);if(!i)throw new Error('No internal state for Global');if(opaque!==undefined){i.opaque=opaque}else if(!i.opaque){i.opaque=wasm.wasmNewGlobal()}return i.opaque}"
"function unwrapImports(importObject={}){const result=[];for(const[moduleName,moduleImports]of Object.entries(importObject)){if(!moduleImports||typeof moduleImports!=='object')continue;for(const[name,v]of Object.entries(moduleImports)){let val;let initialValue;let kind;if(typeof v==='function'){kind='function';val=v}else if(v instanceof Global){kind='global';initialValue=v.value;val=bindGlobal(v)}else if(typeof v==='number'||typeof v==='bigint'){kind='global';initialValue=v;val=v}else if(v instanceof Memory){kind='memory';val=v}else if(v instanceof Table){kind='table';val=v}else{throw new LinkError('Unsupported import type for\"'+moduleName+'.'+name+'\"')}result.push({module:moduleName,name,kind,val,i:initialValue})}}return result}"
"function wrapExports(ex){const e=Object.create(null);for(const v of ex){if(v.kind==='function'){const fn=callFunc.bind(null,v.val);Object.defineProperty(fn,'name',{value:v.name});e[v.name]=fn}else if(v.kind==='global'){const g=new Global({value:v.type,mutable:v.mutable});bindGlobal(g,v.val);e[v.name]=g}else if(v.kind==='memory'){e[v.name]=proto(v.val,Memory)}else if(v.kind==='table'){e[v.name]=proto(v.val,Table)}else{throw new LinkError('Unsupported export type');}}return Object.freeze(e)}"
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
"Object.defineProperty(Table.prototype,'get',{value:function(index){const v=wasm.wasmTableGet(this,index);if(wasm.wasmTableKind(this)===1)return v;if(!v)return null;return callFunc.bind(null,v)},writable:true,configurable:true,enumerable:true,});"
"async function compile(bytes){return new Module(bytes)}"
"async function compileStreaming(source){const res=await source;if(!(res instanceof Response))throw new TypeError('WebAssembly.compileStreaming requires a Response object or a promise resolving to one');if(!res.ok)throw new TypeError('WebAssembly.compileStreaming failed: HTTP status code '+res.status);const ct=res.headers&&typeof res.headers.get==='function'?res.headers.get('content-type'):null;if(!ct||String(ct).trim().toLowerCase()!=='application/wasm')throw new TypeError('WebAssembly.compileStreaming requires content type application/wasm, got '+ct);const buf=await res.arrayBuffer();return compile(buf)}"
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
