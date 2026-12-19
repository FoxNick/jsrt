#include "../../util/debug.h"
#include "dgram_internal.h"

// socket.setBroadcast(flag)
JSValue js_dgram_socket_set_broadcast(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSDgramSocket* socket = JS_GetOpaque(this_val, js_dgram_socket_class_id);
  if (!socket) {
    return JS_ThrowTypeError(ctx, "Not a dgram.Socket instance");
  }

  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "Missing required argument: flag");
  }

  int flag = JS_ToBool(ctx, argv[0]);
  int result = uv_udp_set_broadcast(&socket->handle, flag);

  if (result < 0) {
    return JS_ThrowInternalError(ctx, "Failed to set broadcast: %s", uv_strerror(result));
  }

  return JS_UNDEFINED;
}

// socket.setTTL(ttl)
JSValue js_dgram_socket_set_ttl(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSDgramSocket* socket = JS_GetOpaque(this_val, js_dgram_socket_class_id);
  if (!socket) {
    return JS_ThrowTypeError(ctx, "Not a dgram.Socket instance");
  }

  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "Missing required argument: ttl");
  }

  int ttl;
  if (JS_ToInt32(ctx, &ttl, argv[0]) < 0) {
    return JS_EXCEPTION;
  }

  if (ttl < 1 || ttl > 255) {
    return JS_ThrowRangeError(ctx, "TTL must be between 1 and 255");
  }

  int result = uv_udp_set_ttl(&socket->handle, ttl);
  if (result < 0) {
    return JS_ThrowInternalError(ctx, "Failed to set TTL: %s", uv_strerror(result));
  }

  return JS_UNDEFINED;
}

// socket.getSendBufferSize()
JSValue js_dgram_socket_get_send_buffer_size(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSDgramSocket* socket = JS_GetOpaque(this_val, js_dgram_socket_class_id);
  if (!socket) {
    return JS_ThrowTypeError(ctx, "Not a dgram.Socket instance");
  }

  int size = 0;
  int result = uv_send_buffer_size((uv_handle_t*)&socket->handle, &size);

  if (result < 0) {
    return JS_ThrowInternalError(ctx, "Failed to get send buffer size: %s", uv_strerror(result));
  }

  return JS_NewInt32(ctx, size);
}

// socket.getRecvBufferSize()
JSValue js_dgram_socket_get_recv_buffer_size(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSDgramSocket* socket = JS_GetOpaque(this_val, js_dgram_socket_class_id);
  if (!socket) {
    return JS_ThrowTypeError(ctx, "Not a dgram.Socket instance");
  }

  int size = 0;
  int result = uv_recv_buffer_size((uv_handle_t*)&socket->handle, &size);

  if (result < 0) {
    return JS_ThrowInternalError(ctx, "Failed to get receive buffer size: %s", uv_strerror(result));
  }

  return JS_NewInt32(ctx, size);
}

// socket.setSendBufferSize(size)
JSValue js_dgram_socket_set_send_buffer_size(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSDgramSocket* socket = JS_GetOpaque(this_val, js_dgram_socket_class_id);
  if (!socket) {
    return JS_ThrowTypeError(ctx, "Not a dgram.Socket instance");
  }

  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "Missing required argument: size");
  }

  int size;
  if (JS_ToInt32(ctx, &size, argv[0]) < 0) {
    return JS_EXCEPTION;
  }

  if (size < 0) {
    return JS_ThrowRangeError(ctx, "Size must be a positive number");
  }

  int result = uv_send_buffer_size((uv_handle_t*)&socket->handle, &size);

  if (result < 0) {
    return JS_ThrowInternalError(ctx, "Failed to set send buffer size: %s", uv_strerror(result));
  }

  return JS_UNDEFINED;
}

// socket.setRecvBufferSize(size)
JSValue js_dgram_socket_set_recv_buffer_size(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSDgramSocket* socket = JS_GetOpaque(this_val, js_dgram_socket_class_id);
  if (!socket) {
    return JS_ThrowTypeError(ctx, "Not a dgram.Socket instance");
  }

  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "Missing required argument: size");
  }

  int size;
  if (JS_ToInt32(ctx, &size, argv[0]) < 0) {
    return JS_EXCEPTION;
  }

  if (size < 0) {
    return JS_ThrowRangeError(ctx, "Size must be a positive number");
  }

  int result = uv_recv_buffer_size((uv_handle_t*)&socket->handle, &size);

  if (result < 0) {
    return JS_ThrowInternalError(ctx, "Failed to set receive buffer size: %s", uv_strerror(result));
  }

  return JS_UNDEFINED;
}

// Connected UDP operations (uv_udp_connect / uv_udp_getpeername).
// socket.connect(port[, address][, callback])
JSValue js_dgram_socket_connect(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSDgramSocket* socket = JS_GetOpaque(this_val, js_dgram_socket_class_id);
  if (!socket) return JS_ThrowTypeError(ctx, "Not a dgram.Socket instance");
  if (argc < 1 || !JS_IsNumber(argv[0])) return JS_ThrowTypeError(ctx, "connect requires a port");

  int port = 0;
  JS_ToInt32(ctx, &port, argv[0]);
  const char* address = NULL;
  JSValue callback = JS_UNDEFINED;
  int idx = 1;
  if (idx < argc && JS_IsString(argv[idx])) { address = JS_ToCString(ctx, argv[idx]); idx++; }
  if (!address) address = (socket->family == AF_INET6) ? "::1" : "127.0.0.1";
  if (idx < argc && JS_IsFunction(ctx, argv[idx])) callback = argv[idx];

  struct sockaddr_storage addr;
  memset(&addr, 0, sizeof(addr));
  int r;
  if (socket->family == AF_INET6)
    r = uv_ip6_addr(address, port, (struct sockaddr_in6*)&addr);
  else
    r = uv_ip4_addr(address, port, (struct sockaddr_in*)&addr);
  JS_FreeCString(ctx, address);
  if (r < 0) return JS_ThrowTypeError(ctx, "Invalid address: %s", uv_strerror(r));

  r = uv_udp_connect(&socket->handle, (const struct sockaddr*)&addr);
  if (r < 0) return JS_ThrowInternalError(ctx, "connect failed: %s", uv_strerror(r));
  socket->connected = true;
  socket->peer_addr = addr;

  if (!JS_IsUndefined(callback)) {
    JSValue r2 = JS_Call(ctx, callback, JS_UNDEFINED, 0, NULL);
    if (JS_IsException(r2)) JS_FreeValue(ctx, r2); else JS_FreeValue(ctx, r2);
  }
  return JS_UNDEFINED;
}

// socket.disconnect()
JSValue js_dgram_socket_disconnect(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)argc; (void)argv;
  JSDgramSocket* socket = JS_GetOpaque(this_val, js_dgram_socket_class_id);
  if (!socket) return JS_ThrowTypeError(ctx, "Not a dgram.Socket instance");
  int r = uv_udp_connect(&socket->handle, NULL);
  if (r < 0) return JS_ThrowInternalError(ctx, "disconnect failed: %s", uv_strerror(r));
  socket->connected = false;
  memset(&socket->peer_addr, 0, sizeof(socket->peer_addr));
  return JS_UNDEFINED;
}

// socket.remoteAddress() -> { address, port, family }
JSValue js_dgram_socket_remote_address(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)argc; (void)argv;
  JSDgramSocket* socket = JS_GetOpaque(this_val, js_dgram_socket_class_id);
  if (!socket) return JS_ThrowTypeError(ctx, "Not a dgram.Socket instance");
  if (!socket->connected) return JS_NULL;

  struct sockaddr_storage addr;
  int namelen = (int)sizeof(addr);
  int r = uv_udp_getpeername(&socket->handle, (struct sockaddr*)&addr, &namelen);
  if (r < 0) return JS_NULL;

  char host[128];
  int port = 0;
  const char* family = "IPv4";
  if (addr.ss_family == AF_INET6) {
    uv_ip6_name((const struct sockaddr_in6*)&addr, host, sizeof(host));
    port = ntohs(((struct sockaddr_in6*)&addr)->sin6_port);
    family = "IPv6";
  } else {
    uv_ip4_name((const struct sockaddr_in*)&addr, host, sizeof(host));
    port = ntohs(((struct sockaddr_in*)&addr)->sin_port);
  }
  JSValue obj = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, obj, "address", JS_NewString(ctx, host));
  JS_SetPropertyStr(ctx, obj, "port", JS_NewInt32(ctx, port));
  JS_SetPropertyStr(ctx, obj, "family", JS_NewString(ctx, family));
  return obj;
}
