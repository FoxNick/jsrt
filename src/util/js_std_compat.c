/*
 * js_std_compat.c - 提供 QuickJS std 辅助符号 js_std_dump_error
 *
 * Bellard 版 quickjs-libc.c 导出 js_std_dump_error；删除 deps/quickjs 后
 * 该符号缺失。这里用公开 QuickJS API 实现一个语义等价版本：取当前异常，
 * 打印其 stack（或异常本身）到 stderr，然后释放。不依赖任何引擎内部函数，
 * 兼容 QuickJS-NG/turbo 的公开 API。
 *
 * 打印逻辑复用 js_std_dump_error_value.c 中的实现，避免两处代码分叉。
 */
#include "quickjs.h"

#include <stdio.h>

void js_std_dump_error_value(JSContext *ctx, JSValueConst exc);

void js_std_dump_error(JSContext *ctx)
{
    JSValue exc = JS_GetException(ctx);
    js_std_dump_error_value(ctx, exc);
    JS_FreeValue(ctx, exc);
}
