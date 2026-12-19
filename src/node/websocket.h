#ifndef __JSRT_NODE_WEBSOCKET_H__
#define __JSRT_NODE_WEBSOCKET_H__

#include "../runtime.h"
#include "quickjs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Register global WebSocket / MessageEvent / CloseEvent. */
void JSRT_RuntimeSetupWebSocket(JSRT_Runtime* rt);

/* `ws` CommonJS module initializer. */
JSValue JSRT_InitNodeWS(JSContext* ctx);

/* `ws` ESM module initializer. */
int js_node_ws_init(JSContext* ctx, JSModuleDef* m);

#ifdef __cplusplus
}
#endif

#endif
