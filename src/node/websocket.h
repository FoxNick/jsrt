#ifndef __JSRT_NODE_WEBSOCKET_H__
#define __JSRT_NODE_WEBSOCKET_H__

#include "../runtime.h"
#include "quickjs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Register global WebSocket / MessageEvent / CloseEvent. */
void JSRT_RuntimeSetupWebSocket(JSRT_Runtime* rt);

/* Server-side upgrade hooks. The HTTP layer calls jsrt_ws_server_feed() from
 * its socket 'data' handler once a connection has been upgraded to WebSocket,
 * so the net layer's uv_read_start remains the sole reader of the fd. Before
 * feeding, call jsrt_ws_server_attach() to associate the upgraded WSClient
 * with the net socket (no extra libuv handle is created for server sockets). */
void jsrt_ws_server_attach(JSContext* ctx, JSValueConst socket, void* wsclient);
void jsrt_ws_server_feed(JSContext* ctx, JSValueConst socket, const uint8_t* data, size_t len);
void jsrt_ws_server_detach(JSContext* ctx, JSValueConst socket);

/* `ws` CommonJS module initializer. */
JSValue JSRT_InitNodeWS(JSContext* ctx);

/* `ws` ESM module initializer. */
int js_node_ws_init(JSContext* ctx, JSModuleDef* m);

#ifdef __cplusplus
}
#endif

#endif
