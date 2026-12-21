/* quickjs-compat.h
 * 桥接 Bellard(qjs_ultra) 源码与 QuickJS-NG 0.17.0(turbo) 的 API 命名差异。
 * 在包含 <quickjs.h> 之后包含本文件。仅为缺失符号提供映射，不改变 ABI。
 */
#ifndef QUICKJS_COMPAT_H
#define QUICKJS_COMPAT_H

#include "quickjs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* --- Bellard JS_StrictEq / JS_SameValue -> NG JS_IsStrictEqual / JS_IsSameValue --- */
#ifndef JS_StrictEq
#define JS_StrictEq       JS_IsStrictEqual
#endif
#ifndef JS_SameValue
#define JS_SameValue      JS_IsSameValue
#endif
#ifndef JS_SameValueZero
#define JS_SameValueZero  JS_IsSameValueZero
#endif

/* --- JS_ThrowEvalError: NG 无专用函数，用 SyntaxError 语义承载 --- */
JSValue jsrt_compat_throw_eval_error(JSContext *ctx, const char *fmt, ...);
#define JS_ThrowEvalError jsrt_compat_throw_eval_error

/* --- JS_IsTypedArray: NG 用 JS_GetTypedArrayType >= 0 判定 --- */
int jsrt_compat_is_typed_array(JSValueConst v);
#define JS_IsTypedArray jsrt_compat_is_typed_array

/* --- JS_NewOpaque: 仅注释引用，无需实现；保留为空宏避免误用 --- */
#ifndef JS_NewOpaque
#define JS_NewOpaque(ctx, ptr) JS_MKPTR(JS_TAG_OBJECT, (ptr))
#endif

/* --- JS_NewClassID: Bellard 单参数 -> NG 需 rt。
 * 通过 jsrt_compat_set_runtime() 保存当前 JSRuntime（在 JSRT_RuntimeNew 中最早调用），
 * compat 实现转调 NG 的真实 JS_NewClassID(rt, &id)，确保 class_id 由引擎从
 * rt->class_array 正确分配，避免高位 id 越界崩溃。 --- */
void jsrt_compat_set_runtime(JSRuntime *rt);
JSClassID jsrt_compat_new_class_id(JSClassID *pclass_id);
#define JS_NewClassID(pclass_id) jsrt_compat_new_class_id(pclass_id)

/* --- JS_IsArray(ctx, val) -> JS_IsArray(val) --- */
#define JS_IsArray(ctx, val) JS_IsArray((val))

/* --- JS_IsError(ctx, val) -> JS_IsError(val) --- */
#define JS_IsError(ctx, val) JS_IsError((val))

/* --- Pointer smuggling: exact 64-bit round trip via BigInt64 ---
 * JS_NewInt64 degrades to double (53-bit mantissa) outside int32 range.
 * Android (scudo) heap addresses are ~2^62 (0xb4.. prefix), so a pointer
 * smuggled through JS_NewInt64/JS_ToInt64 is silently rounded (e.g.
 * 0x...980 -> 0x...800), breaking magic checks and dispatching callbacks
 * to the wrong connection. BigInt64 is exact for the full 64-bit range. */
static inline JSValue jsrt_ptr_to_js(JSContext *ctx, void *ptr) {
    return JS_NewBigInt64(ctx, (int64_t)(uintptr_t)ptr);
}

static inline void *jsrt_js_to_ptr(JSContext *ctx, JSValueConst val) {
    int64_t ip = 0;
    JS_ToInt64Ext(ctx, &ip, val);
    return (void *)(uintptr_t)ip;
}

/* --- JS_IsBigInt(ctx, val) -> JS_IsBigInt(val) --- */
#define JS_IsBigInt(ctx, val) JS_IsBigInt((val))

/* --- JS_NewArrayBuffer: Bellard 6 参数(无 max_len)，NG 7 参数(多 max_len)。
 * 调用点为 (ctx, buf, len, free_func, opaque, is_shared)。
 *
 * 【关键修复 2026-11-30】max_len 必须为 0！
 * NG 中 max_len > 0 表示创建 "resizable ArrayBuffer"（Bellard 无此语义），
 * 会启用 transfer/resize 路径（js_array_buffer_transfer/resize），对同一
 * backing store 重复 realloc/free。jsrt 全部代码按 Bellard 固定大小 buffer
 * 编写，一旦 Buffer/crypto 操作触发 resize，就 double-free -> 真机崩溃。
 * 传 0 = 不可 resize，与 Bellard 语义完全一致。
 *
 * 回调：NG 的 realloc 回调在释放时以 new_size==0 调用，jsrt 传入的
 * Bellard free_func 均为 free(ptr) 语义（jsrt_subtle_buf_free 即 free）。
 * 用 void* 不透明接收，free_func!=NULL 时统一走 jsrt_compat_arraybuffer_realloc_owned：
 * new_size==0 -> free(ptr)，否则 realloc，确保外部 malloc 的 buf 只被释放一次。
 * free_func==NULL（外部持有，如 WebAssembly.Memory.buffer 由 wasm3 管理）时不
 * 安装回调，引擎 finalize 不会碰外部内存。 --- */
void *jsrt_compat_arraybuffer_realloc_owned(JSRuntime *rt, void *opaque, void *ptr, size_t new_size);
/* Bellard 6 参数 -> NG 7 参数适配。free_func 语义分级：
 * - 非 NULL：malloc 语义的 free 回调，安装 jsrt_compat_arraybuffer_realloc_owned
 *   （finalize 时 free(ptr)，兼容 js_buffer_data_free/jsrt_subtle_buf_free）。
 * - NULL：外部持有（Bellard：引擎不管理 buf 生命周期），不安装任何回调，
 *   引擎的 js_array_buffer_finalizer 就不会 free 外部内存。 */
static inline JSValue JS_NewArrayBuffer_compat(JSContext *ctx, uint8_t *buf, size_t len,
                                               void *free_func, void *opaque, int is_shared) {
    if (free_func == NULL) {
        return JS_NewArrayBuffer(ctx, buf, len, /*max_len*/ 0,
                                 NULL, opaque, (bool)is_shared);
    }
    return JS_NewArrayBuffer(ctx, buf, len, /*max_len*/ 0,
                             jsrt_compat_arraybuffer_realloc_owned, opaque, (bool)is_shared);
}
#define JS_NewArrayBuffer(ctx, buf, len, free_func, opaque, is_shared) \
    JS_NewArrayBuffer_compat((ctx), (buf), (len), (void *)(free_func), (opaque), (is_shared))

#ifdef __cplusplus
}
#endif

#endif /* QUICKJS_COMPAT_H */
