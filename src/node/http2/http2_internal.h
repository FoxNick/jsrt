#ifndef JSRT_HTTP2_INTERNAL_H
#define JSRT_HTTP2_INTERNAL_H
#include <quickjs.h>
#include "../node_modules.h"
JSValue JSRT_InitNodeHttp2(JSContext* ctx);
int js_node_http2_init(JSContext* ctx, JSModuleDef* m);
#endif
