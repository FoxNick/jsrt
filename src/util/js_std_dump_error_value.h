/*
 * js_std_dump_error_value.h - 打印一个已知的异常值
 *
 * 见 js_std_dump_error_value.c 的说明：js_std_dump_error(ctx) 会自行读取
 * 引擎的异常槽，调用方若已取走异常就会打印 "[uninitialized]"。
 */
#ifndef JSRT_JS_STD_DUMP_ERROR_VALUE_H
#define JSRT_JS_STD_DUMP_ERROR_VALUE_H

#include <quickjs.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 打印 exc（一个已取出的异常值）到 stderr。 */
void js_std_dump_error_value(JSContext* ctx, JSValueConst exc);

#ifdef __cplusplus
}
#endif

#endif /* JSRT_JS_STD_DUMP_ERROR_VALUE_H */
