/*
 * js_std_compat.c - 提供 QuickJS std 辅助符号 js_std_dump_error
 *
 * Bellard 版 quickjs-libc.c 导出 js_std_dump_error；删除 deps/quickjs 后
 * 该符号缺失。这里用公开 QuickJS API 实现一个语义等价版本：取当前异常，
 * 打印其 stack（或异常本身）到 stderr，然后释放。不依赖任何引擎内部函数，
 * 兼容 QuickJS-NG/turbo 的公开 API。
 */
#include "quickjs.h"
#include <stdio.h>

void js_std_dump_error(JSContext *ctx)
{
    JSValue exc = JS_GetException(ctx);
    JSValue stack = JS_IsObject(exc) ? JS_GetPropertyStr(ctx, exc, "stack")
                                     : JS_UNDEFINED;
    if (!JS_IsUndefined(stack) && !JS_IsException(stack)) {
        const char *s = JS_ToCString(ctx, stack);
        if (s) {
            fputs(s, stderr);
            fputc('\n', stderr);
            JS_FreeCString(ctx, s);
        }
        JS_FreeValue(ctx, stack);
    } else {
        const char *s = JS_ToCString(ctx, exc);
        if (s) {
            fputs(s, stderr);
            fputc('\n', stderr);
            JS_FreeCString(ctx, s);
        }
    }
    if (!JS_IsUndefined(stack) && JS_IsException(stack))
        JS_FreeValue(ctx, stack);
    JS_FreeValue(ctx, exc);
}
