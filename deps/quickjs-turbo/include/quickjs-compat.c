/* quickjs-compat.c — Bellard -> QuickJS-NG API 桥接实现（非 inline 部分） */
#include <stdlib.h>
#include "quickjs-compat.h"

/* 当前 JSRuntime，由 JSRT_RuntimeNew 在 JS_NewRuntime() 之后设置。
 * NG 的 JS_NewClassID(rt, &id) 需要真实 rt 分配 class_id（写入 rt->class_array），
 * 而 jsrt 源码里所有调用点都是 Bellard 单参数形式且多在初始化函数中无法直接取 rt。
 *
 * thread-local: 每个线程有自己的 runtime 绑定。worker 线程创建独立 runtime 时
 * 不会覆盖主线程的绑定，避免多线程 JSRT_RuntimeNew 时 class_id 分配到错误的 rt。
 * 每个 runtime 只在其创建线程上做初始化，所以 thread-local 语义正确。 */
#if defined(_MSC_VER)
  #define JSRT_COMPAT_TLS __declspec(thread)
#elif defined(__GNUC__) || defined(__clang__)
  #define JSRT_COMPAT_TLS __thread
#else
  #define JSRT_COMPAT_TLS
#endif
static JSRT_COMPAT_TLS JSRuntime *jsrt_compat_rt = NULL;

void jsrt_compat_set_runtime(JSRuntime *rt) {
    jsrt_compat_rt = rt;
}

JSClassID jsrt_compat_new_class_id(JSClassID *pclass_id) {
    if (!jsrt_compat_rt) {
        /* 兜底：尚无 runtime 时不应发生；用静态 id 避免崩溃，但正常路径不会走到 */
        static JSClassID fallback_id = 0x40000000;
        if (*pclass_id == 0) *pclass_id = fallback_id++;
        return *pclass_id;
    }
#undef JS_NewClassID
    return JS_NewClassID(jsrt_compat_rt, pclass_id);
}

/* NG 中 JS_ThrowEvalError 无对应函数；用 SyntaxError 承载即可（语义接近） */
JSValue jsrt_compat_throw_eval_error(JSContext *ctx, const char *fmt, ...) {
    return JS_ThrowSyntaxError(ctx, "%s", fmt ? fmt : "eval error");
}

int jsrt_compat_is_typed_array(JSValueConst v) {
    return JS_GetTypedArrayType(v) >= 0;
}

/* NG 要求的 ArrayBuffer realloc 回调。jsrt 传入的 Bellard free_func 都是
 * "free(ptr)" 语义，这里提供标准 realloc 行为：new_size=0 释放，否则 realloc。
 * 忽略 opaque/free_func（jsrt 唯一实际回调 jsrt_subtle_buf_free 就是 free(ptr)）。
 *
 * 例外：free_func == NULL 表示"外部持有，绝不释放"（Bellard 语义：NULL 回调 =
 * 调用方自己管理 buf 生命周期，例如 WebAssembly.Memory 的 buffer 由 wasm3
 * m3_FreeMemory 管理）。对这类 buffer 安装 free 回调会在 JSArrayBuffer
 * finalize 时 free 掉外部内存，随后外部所有者再次释放 -> free(): invalid pointer
 * 崩溃（drpy-node 央视大全源即因此 SIGABRT）。因此 NULL 时返回 NULL，让引擎
 * 不安装回调。 */
void *jsrt_compat_arraybuffer_realloc_owned(JSRuntime *rt, void *opaque, void *ptr, size_t new_size) {
    (void)rt; (void)opaque;
    if (new_size == 0) {
        free(ptr);
        return NULL;
    }
    return realloc(ptr, new_size);
}
