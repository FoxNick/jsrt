#ifndef JSRT_NODE_NET_INTERNAL_H
#define JSRT_NODE_NET_INTERNAL_H

#include <stdlib.h>
#include <string.h>
#include <uv.h>
#include "../../runtime.h"
#include "../node_modules.h"

// Class IDs for networking classes
extern __thread JSClassID js_server_class_id;
extern __thread JSClassID js_socket_class_id;

// Type tags for cleanup callback to distinguish structs
#define NET_TYPE_SOCKET 0x534F434B  // 'SOCK' in hex
#define NET_TYPE_SERVER 0x53525652  // 'SRVR' in hex

typedef struct JSPendingWrite {
  char* data;
  size_t len;
  struct JSPendingWrite* next;
} JSPendingWrite;

// TLS integration hooks. The net layer knows nothing about OpenSSL; the
// https module installs these function pointers to wrap accepted TCP
// connections with a TLS layer (memory-BIO backed) and to encrypt/decrypt
// application data. All hooks are optional; when tls_wrap is NULL the net
// layer behaves as plain TCP.
typedef struct {
  /* Wrap a newly accepted connection fd with TLS. Returns an opaque SSL
   * handle stored on the connection (conn->tls), or NULL on failure. */
  void* (*tls_wrap)(JSContext* ctx, void* ssl_ctx, int fd, bool server,
                    JSValue js_socket);
  /* Feed ciphertext read from the socket into TLS; invoke JS 'data' events
   * with decrypted plaintext. Returns 0 ok, <0 on fatal TLS error. */
  int (*tls_on_ciphertext)(void* tls, const char* data, size_t len);
  /* Encrypt plaintext and send it via uv_write on the connection. The hook
   * owns the produced ciphertext buffer until uv_write completes (it must
   * use a write-complete callback that frees it). Returns 0 ok. */
  int (*tls_write_plaintext)(void* tls, const char* data, size_t len);
  /* Free the TLS handle (called from the socket finalizer). */
  void (*tls_free)(void* tls);
  /* Start/perform the TLS handshake after accept. */
  int (*tls_handshake)(void* tls);
  /* Free a server SSL_CTX (called when the net server is freed). */
  void (*tls_free_ctx)(void* ssl_ctx);
} JSNetTLSHooks;

extern JSNetTLSHooks g_net_tls_hooks;

// Connection state
typedef struct {
  uint32_t type_tag;  // Must be first field for cleanup callback
  JSContext* ctx;
  JSValue server_obj;
  JSValue socket_obj;
  JSValue client_request_obj;
  uv_tcp_t handle;
  uv_connect_t connect_req;
  uv_shutdown_t shutdown_req;
  uv_getaddrinfo_t getaddrinfo_req;  // For DNS hostname resolution
  uv_timer_t* timeout_timer;         // Allocated pointer instead of embedded handle
  char* host;
  int port;
  bool connected;
  bool destroyed;
  bool connecting;
  bool paused;
  bool in_callback;  // Prevent finalization during callback execution
  bool timeout_enabled;
  bool timeout_timer_initialized;  // Track if timer was allocated and initialized
  int close_count;                 // Number of handles that need to close before freeing
  unsigned int timeout_ms;
  size_t bytes_read;
  size_t bytes_written;
  bool had_error;        // Track error state for close event
  bool close_emitted;    // Ensure 'close' is emitted exactly once
  char* encoding;        // Encoding for data events ('utf8', 'hex', 'base64', etc.)
  void* tls;             // Opaque TLS handle when this connection is TLS-wrapped
  bool tls_ready;        // TLS handshake completed
  bool allow_half_open;  // Allow half-open TCP connections
  bool end_after_connect;
  bool is_http_client;
  JSPendingWrite* pending_writes_head;
  JSPendingWrite* pending_writes_tail;
} JSNetConnection;

// Server state
typedef struct {
  uint32_t type_tag;  // Must be first field for cleanup callback
  JSContext* ctx;
  JSValue server_obj;
  uv_tcp_t handle;
  bool listening;
  bool destroyed;
  bool in_callback;        // Flag to prevent double-free during callback
  bool timer_initialized;  // Track if timer was initialized
  int close_count;         // Number of handles that need to close before freeing
  char* host;
  int port;
  JSValue listen_callback;     // Store callback for async execution
  JSValue close_callback;      // Store callback for close() method
  uv_timer_t* callback_timer;  // Allocated pointer instead of embedded handle
  void* ssl_ctx;               // Non-NULL for TLS servers (HTTPS); passed to tls_wrap
} JSNetServer;

// Helper function to add EventEmitter methods to an object
void add_event_emitter_methods(JSContext* ctx, JSValue obj);

// Callback functions (from net_callbacks.c)
void on_getaddrinfo(uv_getaddrinfo_t* req, int status, struct addrinfo* res);
void on_socket_read(uv_stream_t* stream, ssize_t nread, const uv_buf_t* buf);
void on_socket_alloc(uv_handle_t* handle, size_t suggested_size, uv_buf_t* buf);
void on_connection(uv_stream_t* server, int status);
void on_connect(uv_connect_t* req, int status);
void on_socket_timeout(uv_timer_t* timer);
void on_listen_callback_timer(uv_timer_t* timer);
void on_socket_write_complete(uv_write_t* req, int status);
void on_shutdown(uv_shutdown_t* req, int status);

// Unified once-only close emission + handle teardown (from net_callbacks.c)
void js_net_emit_close_once(JSNetConnection* conn);
void js_net_destroy_on_error(JSNetConnection* conn, int had_error);

// Timer cleanup helpers (from net_finalizers.c)
void socket_timeout_timer_close_callback(uv_handle_t* handle);
void server_callback_timer_close_callback(uv_handle_t* handle);

// Socket methods (from net_socket.c)
JSValue js_socket_connect(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_write(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_end(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_destroy(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_pause(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_resume(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_set_timeout(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_set_keep_alive(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_set_no_delay(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_set_encoding(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_ref(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_unref(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_address(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_constructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv);

// Server methods (from net_server.c)
JSValue js_server_listen(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_server_close(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_server_address(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_server_get_connections(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_server_ref(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_server_unref(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_server_constructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv);

// Property getters (from net_properties.c)
JSValue js_socket_get_local_address(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_get_local_port(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_get_local_family(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_get_remote_address(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_get_remote_port(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_get_remote_family(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_get_bytes_read(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_get_bytes_written(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_get_connecting(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_get_destroyed(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_get_pending(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_get_ready_state(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_socket_get_buffer_size(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

// Finalizers (from net_finalizers.c)
void socket_close_callback(uv_handle_t* handle);
void js_socket_finalizer(JSRuntime* rt, JSValue val);
void server_close_callback(uv_handle_t* handle);
void server_timer_close_callback(uv_handle_t* handle);
void js_server_finalizer(JSRuntime* rt, JSValue val);
void jsrt_net_cleanup_deferred(JSRT_Runtime* rt);

// Module functions (from net_module.c)
JSValue js_net_create_server(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue js_net_connect(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

// Pending write helpers (from net_socket.c)
bool js_net_connection_queue_write(JSNetConnection* conn, const char* data, size_t len);
JSPendingWrite* js_net_connection_detach_pending_writes(JSNetConnection* conn);
void js_net_connection_free_pending_list(JSPendingWrite* head);
void js_net_connection_clear_pending_writes(JSNetConnection* conn);

// GC protection helpers (from net_finalizers.c)
void jsrt_net_add_active_socket_ref(JSContext* ctx, JSNetConnection* conn);
void jsrt_net_remove_active_socket_ref(JSContext* ctx, JSNetConnection* conn);

#endif  // JSRT_NODE_NET_INTERNAL_H
