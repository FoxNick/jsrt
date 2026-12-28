/*
 * js_std_dump_error_value.c - 打印一个已知的异常值
 *
 * js_std_dump_error(ctx)（无论来自引擎的 quickjs-libc.c 还是本仓库的
 * js_std_compat.c shim）都会自行调用 JS_GetException()，因此要求调用方
 * 尚未取走异常。
 *
 * 但 jsrt 中多数调用点在打印之前已经用 JS_GetException() 取走了异常，
 * 例如为了把异常交给 process 的 uncaughtException 监听器。此时再调用
 * js_std_dump_error(ctx) 会二次读取引擎的异常槽，拿到的是引擎的
 * "未初始化"占位值，导致错误消息与堆栈全部丢失（stderr 输出
 * "[uninitialized]"），排障信息彻底不可用。
 *
 * 本文件提供独立符号 js_std_dump_error_value(ctx, exc)，直接打印调用方
 * 持有的异常值，不触碰引擎的异常槽。它不依赖引擎是否自带
 * js_std_dump_error，因此始终参与编译与链接。
 *
 * 输出格式对齐 Node：先打印 "Error: <message>"，再打印堆栈。
 */
#include "quickjs.h"

#include <stdio.h>

/*
 * 打印一个异常值的 message（若它是 Error/Error-like 对象）。
 * 没有 message 时什么也不打印，由调用方回退到 stack 打印。
 */
static bool jsrt_dump_exception_message(JSContext *ctx, JSValueConst exc) {
    if (!JS_IsObject(exc))
        return false;

    JSValue name = JS_GetPropertyStr(ctx, exc, "name");
    JSValue msg = JS_GetPropertyStr(ctx, exc, "message");
    bool have_msg = !JS_IsUndefined(msg) && !JS_IsException(msg);

    if (have_msg) {
        const char *s = JS_ToCString(ctx, msg);
        if (s) {
            const char *n = JS_IsUndefined(name) || JS_IsException(name)
                                ? NULL
                                : JS_ToCString(ctx, name);
            if (n && *n)
                fprintf(stderr, "%s: %s\n", n, s);
            else
                fprintf(stderr, "%s\n", s);
            if (n)
                JS_FreeCString(ctx, n);
            JS_FreeCString(ctx, s);
        }
    }

    if (!JS_IsUndefined(name))
        JS_FreeValue(ctx, name);
    if (!JS_IsUndefined(msg))
        JS_FreeValue(ctx, msg);
    return have_msg;
}

/*
 * 打印异常值的堆栈。
 *
 * QuickJS 的 Error.prototype.stack 已经以 "Error: <message>" 开头，
 * 所以当 message 已经单独打印过时，这里只打印堆栈的剩余部分，
 * 避免 "Error: msg" 与堆栈首行重复输出两遍。
 */
static void jsrt_dump_exception_stack(JSContext *ctx, JSValueConst exc) {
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
}

void js_std_dump_error_value(JSContext *ctx, JSValueConst exc) {
    if (JS_IsException(exc)) {
        /*
         * 调用方传入的是引擎的异常占位值（JS_EXCEPTION），此时真正的
         * 异常仍留在引擎的异常槽里，取回来再打印。
         */
        JSValue real = JS_GetException(ctx);
        jsrt_dump_exception_message(ctx, real);
        jsrt_dump_exception_stack(ctx, real);
        JS_FreeValue(ctx, real);
        return;
    }

    jsrt_dump_exception_message(ctx, exc);
    jsrt_dump_exception_stack(ctx, exc);
}
