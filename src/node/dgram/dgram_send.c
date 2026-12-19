#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif
#include "../../util/debug.h"
#include "../../util/jsutils.h"
#include "dgram_internal.h"

// socket.send(msg, [offset, length,] port [, address] [, callback])
JSValue js_dgram_socket_send(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSDgramSocket* socket = JS_GetOpaque(this_val, js_dgram_socket_class_id);
  if (!socket) {
    return JS_ThrowTypeError(ctx, "Not a dgram.Socket instance");
  }

  if (socket->destroyed) {
    return JS_ThrowInternalError(ctx, "Socket is destroyed");
  }

  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "Missing required arguments: msg and port");
  }

  // Auto-bind if not bound
  if (!socket->bound) {
    // Bind to random port
    struct sockaddr_storage addr_storage;
    const char* bind_addr = (socket->family == AF_INET6) ? "::" : "0.0.0.0";
    int result;

    if (socket->family == AF_INET) {
      result = uv_ip4_addr(bind_addr, 0, (struct sockaddr_in*)&addr_storage);
    } else {
      result = uv_ip6_addr(bind_addr, 0, (struct sockaddr_in6*)&addr_storage);
    }

    if (result == 0) {
      result = uv_udp_bind(&socket->handle, (struct sockaddr*)&addr_storage, 0);
      if (result == 0) {
        socket->bound = true;

        // Start receiving
        result = uv_udp_recv_start(&socket->handle, on_dgram_alloc, on_dgram_recv);
        if (result == 0) {
          socket->receiving = true;
        }
      }
    }

    if (result < 0) {
      return JS_ThrowInternalError(ctx, "Failed to auto-bind socket: %s", uv_strerror(result));
    }
  }

  // Parse arguments
  JSValue msg = argv[0];
  int offset = 0;
  int length = 0;
  int port = 0;
  const char* address = NULL;
  JSValue callback = JS_UNDEFINED;
  int arg_idx = 1;

  // Unified extraction: Buffer / TypedArray / DataView / ArrayBuffer / string.
  // jsrt_to_bytes() uses side-effect-free class guards, so probing a Buffer
  // (a Uint8Array subclass) no longer leaves a wrong-type TypeError pending
  // in ctx (the catvod-regression bug class), and byteOffset is folded in.
  // tag tells us whether bytes are a GC-managed view or a C string to free.
  jsrt_bytes_t msg_bytes;
  if (jsrt_to_bytes(ctx, &msg_bytes, msg) != 0 || msg_bytes.start == NULL) {
    return JS_ThrowTypeError(ctx, "Message must be a Buffer or string");
  }
  size_t msg_len = msg_bytes.length;
  uint8_t* msg_data = msg_bytes.start;

  // Parse offset and length if provided (4+ arguments means offset/length present)
  if (argc >= 4 && JS_IsNumber(argv[1]) && JS_IsNumber(argv[2])) {
    JS_ToInt32(ctx, &offset, argv[1]);
    JS_ToInt32(ctx, &length, argv[2]);
    arg_idx = 3;

    if (offset < 0 || offset >= (int)msg_len) {
      jsrt_bytes_free(ctx, &msg_bytes);
      return JS_ThrowRangeError(ctx, "Offset out of range");
    }

    if (length < 0 || offset + length > (int)msg_len) {
      jsrt_bytes_free(ctx, &msg_bytes);
      return JS_ThrowRangeError(ctx, "Length out of range");
    }
  } else {
    offset = 0;
    length = msg_len;
  }

  // Parse port (optional when the socket is connected)
  bool explicit_dest = false;
  if (arg_idx < argc && JS_IsNumber(argv[arg_idx])) {
    JS_ToInt32(ctx, &port, argv[arg_idx]);
    arg_idx++;
    explicit_dest = true;
  } else if (!socket->connected) {
    jsrt_bytes_free(ctx, &msg_bytes);
    return JS_ThrowTypeError(ctx, "Port is required");
  }

  // Parse address (optional)
  if (arg_idx < argc && JS_IsString(argv[arg_idx])) {
    address = JS_ToCString(ctx, argv[arg_idx]);
    arg_idx++;
    explicit_dest = true;
  }

  // Parse callback (optional)
  if (arg_idx < argc && JS_IsFunction(ctx, argv[arg_idx])) {
    callback = argv[arg_idx];
  }

  // Default address
  if (!address) {
    address = (socket->family == AF_INET6) ? "::1" : "127.0.0.1";
  }

  // Create send request
  JSDgramSendReq* send_req = malloc(sizeof(JSDgramSendReq));
  if (!send_req) {
    jsrt_bytes_free(ctx, &msg_bytes);
    if (address && strcmp(address, "127.0.0.1") != 0 && strcmp(address, "::1") != 0) {
      JS_FreeCString(ctx, address);
    }
    return JS_ThrowOutOfMemory(ctx);
  }

  send_req->ctx = ctx;
  send_req->socket_obj = JS_DupValue(ctx, this_val);
  send_req->callback = JS_DupValue(ctx, callback);
  send_req->len = length;

  // Copy data
  send_req->data = malloc(length);
  if (!send_req->data) {
    JS_FreeValue(ctx, send_req->socket_obj);
    JS_FreeValue(ctx, send_req->callback);
    free(send_req);
    jsrt_bytes_free(ctx, &msg_bytes);
    if (address && strcmp(address, "127.0.0.1") != 0 && strcmp(address, "::1") != 0) {
      JS_FreeCString(ctx, address);
    }
    return JS_ThrowOutOfMemory(ctx);
  }
  memcpy(send_req->data, msg_data + offset, length);

  // Parse destination address. For a connected socket with no explicit
  // destination, pass NULL so libuv sends to the connected peer.
  struct sockaddr_storage dest_addr;
  struct sockaddr* dest = NULL;
  int result = 0;

  if (!(socket->connected && !explicit_dest)) {
    if (!address) address = (socket->family == AF_INET6) ? "::1" : "127.0.0.1";
    if (socket->family == AF_INET) {
      result = uv_ip4_addr(address, port, (struct sockaddr_in*)&dest_addr);
    } else {
      result = uv_ip6_addr(address, port, (struct sockaddr_in6*)&dest_addr);
    }
    dest = (struct sockaddr*)&dest_addr;
  }

  jsrt_bytes_free(ctx, &msg_bytes);
  if (address && strcmp(address, "127.0.0.1") != 0 && strcmp(address, "::1") != 0) {
    JS_FreeCString(ctx, address);
  }

  if (result < 0) {
    free(send_req->data);
    JS_FreeValue(ctx, send_req->socket_obj);
    JS_FreeValue(ctx, send_req->callback);
    free(send_req);
    return JS_ThrowInternalError(ctx, "Invalid address: %s", uv_strerror(result));
  }

  // Send
  uv_buf_t buf = uv_buf_init(send_req->data, length);
  result = uv_udp_send(&send_req->req, &socket->handle, &buf, 1, dest, on_dgram_send);

  if (result < 0) {
    free(send_req->data);
    JS_FreeValue(ctx, send_req->socket_obj);
    JS_FreeValue(ctx, send_req->callback);
    free(send_req);

    JSValue error = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, error, "message", JS_NewString(ctx, uv_strerror(result)));
    JS_SetPropertyStr(ctx, error, "code", JS_NewString(ctx, uv_err_name(result)));
    JS_SetPropertyStr(ctx, error, "syscall", JS_NewString(ctx, "send"));

    // Call callback with error if provided
    if (!JS_IsUndefined(callback) && JS_IsFunction(ctx, callback)) {
      JSValue argv_cb[] = {error};
      JSValue result_cb = JS_Call(ctx, callback, this_val, 1, argv_cb);
      JS_FreeValue(ctx, result_cb);
    } else {
      // Emit error event if no callback
      JSValue argv_emit[] = {JS_NewString(ctx, "error"), error};
      JSValue emit_func = JS_GetPropertyStr(ctx, this_val, "emit");
      if (JS_IsFunction(ctx, emit_func)) {
        JS_Call(ctx, emit_func, this_val, 2, argv_emit);
      }
      JS_FreeValue(ctx, emit_func);
      JS_FreeValue(ctx, argv_emit[0]);
    }

    JS_FreeValue(ctx, error);
  }

  return JS_UNDEFINED;
}
