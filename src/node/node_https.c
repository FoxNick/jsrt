#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <uv.h>
#include "node_modules.h"
#include "../crypto/crypto.h"
#include "../util/jsutils.h"
#include "net/net_internal.h"

// HTTPS module implementation with full SSL/TLS server support
// This provides Node.js-compatible HTTPS server functionality with certificate loading

// OpenSSL function pointers for SSL/TLS support
typedef struct {
  void* (*SSL_library_init)(void);
  void (*SSL_load_error_strings)(void);
  void* (*TLS_server_method)(void);
  void* (*TLS_client_method)(void);
  void* (*SSL_CTX_new)(const void* method);
  void (*SSL_CTX_free)(void* ctx);
  void* (*SSL_new)(void* ctx);
  void (*SSL_free)(void* ssl);
  int (*SSL_set_fd)(void* ssl, int fd);
  int (*SSL_accept)(void* ssl);
  int (*SSL_connect)(void* ssl);
  int (*SSL_read)(void* ssl, void* buf, int num);
  int (*SSL_write)(void* ssl, const void* buf, int num);
  int (*SSL_shutdown)(void* ssl);
  int (*SSL_get_error)(const void* ssl, int ret);
  void (*SSL_CTX_set_verify)(void* ctx, int mode, void* verify_callback);
  int (*SSL_CTX_use_certificate_file)(void* ctx, const char* file, int type);
  int (*SSL_CTX_use_PrivateKey_file)(void* ctx, const char* file, int type);
  int (*SSL_CTX_check_private_key)(const void* ctx);
  int (*SSL_CTX_use_certificate_chain_file)(void* ctx, const char* file);
  /* BoringSSL/OpenSSL take ossl_ssize_t (ssize_t) here, not int. On aarch64
   * an int argument is zero-extended, so -1 becomes 4294967295. */
  void* (*BIO_new_mem_buf)(const void* buf, long len);
  void* (*PEM_read_bio_X509)(void* bp, void** x, void* cb, void* u);
  void* (*PEM_read_bio_PrivateKey)(void* bp, void** x, void* cb, void* u);
  int (*SSL_CTX_use_certificate)(void* ctx, void* x);
  int (*SSL_CTX_use_PrivateKey)(void* ctx, void* pkey);
  int (*BIO_free)(void* a);
  /* Memory-BIO / SSL-BIO functions for the TLS server data path. */
  void* (*BIO_new)(const void* method);
  const void* (*BIO_s_mem)(void);
  int (*BIO_write)(void* b, const void* data, int len);
  int (*BIO_read)(void* b, void* data, int len);
  long (*BIO_ctrl_pending)(void* b);
  void (*SSL_set_bio)(void* ssl, void* rbio, void* wbio);
  int (*SSL_pending)(const void* ssl);
} ssl_functions_t;

static ssl_functions_t ssl_funcs;
static int ssl_initialized = 0;
static void* ssl_ctx_global = NULL;

// HTTPS Server state
typedef struct {
  JSContext* ctx;
  JSValue server_obj;
  JSValue http_server;  // Underlying HTTP server
  void* ssl_ctx;        // SSL context
  bool listening;
  bool destroyed;
} JSHttpsServer;

// Forward declarations
static JSValue js_https_create_server(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue js_https_request(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue js_https_get(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static int load_ssl_functions(void);
static int load_ssl_certificates(void* ssl_ctx, JSContext* ctx, JSValueConst options);
extern int jsrt_http_server_set_ssl(JSContext* ctx, JSValue server, void* ssl_ctx);

// Placeholder functions for request object methods
static JSValue js_request_write(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue js_request_end(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue js_request_on(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

// Load OpenSSL functions statically linked for SSL/TLS support
static int load_ssl_functions(void) {
  if (ssl_initialized) {
    return 1;  // Already loaded
  }

  // OpenSSL 3.x removed SSL_library_init and SSL_load_error_strings.
  // Use OPENSSL_init_ssl() instead, which handles both.
  ssl_funcs.SSL_library_init = NULL;
  ssl_funcs.SSL_load_error_strings = NULL;
  ssl_funcs.TLS_server_method = (void* (*)(void))TLS_server_method;
  ssl_funcs.TLS_client_method = (void* (*)(void))TLS_client_method;
  ssl_funcs.SSL_CTX_new = (void* (*)(const void*))SSL_CTX_new;
  ssl_funcs.SSL_CTX_free = (void (*)(void*))SSL_CTX_free;
  ssl_funcs.SSL_new = (void* (*)(void*))SSL_new;
  ssl_funcs.SSL_free = (void (*)(void*))SSL_free;
  ssl_funcs.SSL_set_fd = (int (*)(void*, int))SSL_set_fd;
  ssl_funcs.SSL_accept = (int (*)(void*))SSL_accept;
  ssl_funcs.SSL_connect = (int (*)(void*))SSL_connect;
  ssl_funcs.SSL_read = (int (*)(void*, void*, int))SSL_read;
  ssl_funcs.SSL_write = (int (*)(void*, const void*, int))SSL_write;
  ssl_funcs.SSL_shutdown = (int (*)(void*))SSL_shutdown;
  ssl_funcs.SSL_get_error = (int (*)(const void*, int))SSL_get_error;
  ssl_funcs.SSL_CTX_set_verify = (void (*)(void*, int, void*))SSL_CTX_set_verify;
  ssl_funcs.SSL_CTX_use_certificate_file =
      (int (*)(void*, const char*, int))SSL_CTX_use_certificate_file;
  ssl_funcs.SSL_CTX_use_PrivateKey_file =
      (int (*)(void*, const char*, int))SSL_CTX_use_PrivateKey_file;
  ssl_funcs.SSL_CTX_check_private_key =
      (int (*)(const void*))SSL_CTX_check_private_key;
  ssl_funcs.SSL_CTX_use_certificate_chain_file =
      (int (*)(void*, const char*))SSL_CTX_use_certificate_chain_file;
  ssl_funcs.BIO_new_mem_buf = (void* (*)(const void*, long))BIO_new_mem_buf;
  ssl_funcs.PEM_read_bio_X509 =
      (void* (*)(void*, void**, void*, void*))PEM_read_bio_X509;
  ssl_funcs.PEM_read_bio_PrivateKey =
      (void* (*)(void*, void**, void*, void*))PEM_read_bio_PrivateKey;
  ssl_funcs.SSL_CTX_use_certificate = (int (*)(void*, void*))SSL_CTX_use_certificate;
  ssl_funcs.SSL_CTX_use_PrivateKey = (int (*)(void*, void*))SSL_CTX_use_PrivateKey;
  ssl_funcs.BIO_free = (int (*)(void*))BIO_free;
  ssl_funcs.BIO_new = (void* (*)(const void*))BIO_new;
  ssl_funcs.BIO_s_mem = (const void* (*)(void))BIO_s_mem;
  ssl_funcs.BIO_write = (int (*)(void*, const void*, int))BIO_write;
  ssl_funcs.BIO_read = (int (*)(void*, void*, int))BIO_read;
  ssl_funcs.BIO_ctrl_pending = (long (*)(void*))BIO_ctrl_pending;
  ssl_funcs.SSL_set_bio = (void (*)(void*, void*, void*))SSL_set_bio;
  ssl_funcs.SSL_pending = (int (*)(const void*))SSL_pending;

  // Initialize SSL library (OpenSSL 3.x way)
  OPENSSL_init_ssl(OPENSSL_INIT_LOAD_SSL_STRINGS, NULL);

  ssl_initialized = 1;
  return 1;
}

// Load SSL certificates and private key from options
static int load_ssl_certificates(void* ssl_ctx, JSContext* ctx, JSValueConst options) {
  if (!ssl_ctx || !ssl_funcs.SSL_CTX_use_certificate_file) {
    return 0;
  }

  // Try to load certificate from file
  JSValue cert = JS_GetPropertyStr(ctx, options, "cert");
  JSValue key = JS_GetPropertyStr(ctx, options, "key");

  int success = 0;

  // Node accepts cert/key as string (PEM text or a file path) or a
  // Buffer/TypedArray holding PEM bytes. Extract a NUL-terminated C string for
  // each via jsrt_to_bytes (works for both cases).
  jsrt_bytes_t cert_bytes = {0}, key_bytes = {0};
  if (jsrt_to_bytes(ctx, &cert_bytes, cert) != 0 || jsrt_to_bytes(ctx, &key_bytes, key) != 0 ||
      !cert_bytes.start || !key_bytes.start) {
    goto load_done;
  }
  char* cert_str = (char*)malloc(cert_bytes.length + 1);
  char* key_str = (char*)malloc(key_bytes.length + 1);
  if (!cert_str || !key_str) {
    free(cert_str); free(key_str);
    goto load_done;
  }
  memcpy(cert_str, cert_bytes.start, cert_bytes.length); cert_str[cert_bytes.length] = 0;
  memcpy(key_str, key_bytes.start, key_bytes.length); key_str[key_bytes.length] = 0;

  // Try file paths first (works when cert_str/key_str are paths).
  if (ssl_funcs.SSL_CTX_use_certificate_chain_file &&
      ssl_funcs.SSL_CTX_use_certificate_chain_file(ssl_ctx, cert_str) == 1 &&
      ssl_funcs.SSL_CTX_use_PrivateKey_file(ssl_ctx, key_str, 1) == 1 &&  // SSL_FILETYPE_PEM = 1
      ssl_funcs.SSL_CTX_check_private_key(ssl_ctx) == 1) {
    success = 1;
  } else if (ssl_funcs.BIO_new_mem_buf && ssl_funcs.PEM_read_bio_X509 && ssl_funcs.PEM_read_bio_PrivateKey) {
    // Then try PEM text (works for inline PEM strings/Buffers).
    void* cert_bio = ssl_funcs.BIO_new_mem_buf(cert_str, (long)cert_bytes.length);
    void* key_bio = ssl_funcs.BIO_new_mem_buf(key_str, (long)key_bytes.length);
    if (cert_bio && key_bio) {
      void* x509_cert = ssl_funcs.PEM_read_bio_X509(cert_bio, NULL, NULL, NULL);
      void* pkey = ssl_funcs.PEM_read_bio_PrivateKey(key_bio, NULL, NULL, NULL);
      if (x509_cert && pkey &&
          ssl_funcs.SSL_CTX_use_certificate(ssl_ctx, x509_cert) == 1 &&
          ssl_funcs.SSL_CTX_use_PrivateKey(ssl_ctx, pkey) == 1 &&
          ssl_funcs.SSL_CTX_check_private_key(ssl_ctx) == 1) {
        success = 1;
      }
    }
    if (cert_bio) ssl_funcs.BIO_free(cert_bio);
    if (key_bio) ssl_funcs.BIO_free(key_bio);
  }

  free(cert_str);
  free(key_str);

load_done:
  jsrt_bytes_free(ctx, &cert_bytes);
  jsrt_bytes_free(ctx, &key_bytes);
  JS_FreeValue(ctx, cert);
  JS_FreeValue(ctx, key);

  return success;
}

// Connection pool for HTTPS requests with keep-alive support
typedef struct https_connection {
  void* ssl;
  int socket_fd;
  char* hostname;
  int port;
  bool in_use;
  bool keep_alive;
  uint64_t last_used;
  struct https_connection* next;
} https_connection_t;

// Connection pool for HTTPS requests with keep-alive support.
// Per-thread: sockets/ssl state must not be shared across worker runtimes.
static __thread https_connection_t* connection_pool = NULL;
static __thread int max_pool_size = 5;  // Default max connections per host

// Find or create connection from pool
static https_connection_t* get_pooled_connection(const char* hostname, int port, bool keep_alive) {
  uint64_t current_time = (uint64_t)time(NULL);

  // Look for existing connection
  https_connection_t* conn = connection_pool;
  while (conn) {
    if (!conn->in_use && conn->hostname && strcmp(conn->hostname, hostname) == 0 && conn->port == port) {
      // Check if connection is still valid (not timed out)
      if (current_time - conn->last_used < 30) {  // 30 second timeout
        conn->in_use = true;
        conn->last_used = current_time;
        return conn;
      }
    }
    conn = conn->next;
  }

  // No suitable connection found, create new one if pool not full
  int pool_count = 0;
  conn = connection_pool;
  while (conn) {
    pool_count++;
    conn = conn->next;
  }

  if (pool_count >= max_pool_size) {
    return NULL;  // Pool full
  }

  // Create new connection
  https_connection_t* new_conn = (https_connection_t*)malloc(sizeof(https_connection_t));
  if (!new_conn)
    return NULL;

  new_conn->ssl = NULL;
  new_conn->socket_fd = -1;
  new_conn->hostname = strdup(hostname);
  new_conn->port = port;
  new_conn->in_use = true;
  new_conn->keep_alive = keep_alive;
  new_conn->last_used = current_time;
  new_conn->next = connection_pool;
  connection_pool = new_conn;

  return new_conn;
}

// Return connection to pool
static void return_connection_to_pool(https_connection_t* conn) {
  if (!conn)
    return;

  conn->in_use = false;
  conn->last_used = (uint64_t)time(NULL);

  if (!conn->keep_alive) {
    // Close and remove from pool
    if (conn->ssl && ssl_funcs.SSL_free) {
      ssl_funcs.SSL_free(conn->ssl);
    }
    if (conn->socket_fd >= 0) {
      close(conn->socket_fd);
    }

    // Remove from linked list
    if (connection_pool == conn) {
      connection_pool = conn->next;
    } else {
      https_connection_t* prev = connection_pool;
      while (prev && prev->next != conn) {
        prev = prev->next;
      }
      if (prev) {
        prev->next = conn->next;
      }
    }

    free(conn->hostname);
    free(conn);
  }
}

// Enhanced HTTPS Agent class for connection pooling
static JSValue js_https_agent_constructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  JSValue agent = JS_NewObject(ctx);

  // Set default properties
  JS_SetPropertyStr(ctx, agent, "maxSockets", JS_NewInt32(ctx, 5));
  JS_SetPropertyStr(ctx, agent, "maxFreeSockets", JS_NewInt32(ctx, 256));
  JS_SetPropertyStr(ctx, agent, "timeout", JS_NewInt32(ctx, 30000));  // 30 seconds
  JS_SetPropertyStr(ctx, agent, "keepAlive", JS_TRUE);
  JS_SetPropertyStr(ctx, agent, "protocol", JS_NewString(ctx, "https:"));

  // Parse options if provided
  if (argc > 0 && JS_IsObject(argv[0])) {
    JSValue maxSockets = JS_GetPropertyStr(ctx, argv[0], "maxSockets");
    if (JS_IsNumber(maxSockets)) {
      JS_SetPropertyStr(ctx, agent, "maxSockets", JS_DupValue(ctx, maxSockets));
    }
    JS_FreeValue(ctx, maxSockets);

    JSValue keepAlive = JS_GetPropertyStr(ctx, argv[0], "keepAlive");
    if (JS_IsBool(keepAlive)) {
      JS_SetPropertyStr(ctx, agent, "keepAlive", JS_DupValue(ctx, keepAlive));
    }
    JS_FreeValue(ctx, keepAlive);
  }

  return agent;
}

// Enhanced request object methods with connection pooling
static JSValue js_https_request_write(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_UNDEFINED;
  }

  // Get connection from request object
  JSValue conn_ref = JS_GetPropertyStr(ctx, this_val, "_connection");
  if (JS_IsUndefined(conn_ref)) {
    return node_throw_error(ctx, NODE_ERR_INVALID_ARG_VALUE, "No connection available");
  }

  // In a real implementation, this would write data through SSL
  // For now, we'll use the existing fetch infrastructure

  JS_FreeValue(ctx, conn_ref);
  return JS_UNDEFINED;
}

static JSValue js_https_request_end(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Get connection and mark as complete
  JSValue conn_ref = JS_GetPropertyStr(ctx, this_val, "_connection");
  if (!JS_IsUndefined(conn_ref)) {
    // In a real implementation, this would finalize the SSL request
    // and return the connection to pool if keep-alive is enabled
  }

  JS_FreeValue(ctx, conn_ref);
  return JS_UNDEFINED;
}

static JSValue js_https_request_on(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_UNDEFINED;
  }

  // Add EventEmitter functionality for HTTPS requests
  const char* event_name = JS_ToCString(ctx, argv[0]);
  if (event_name) {
    // Store event listeners (simplified implementation)
    if (strcmp(event_name, "response") == 0 || strcmp(event_name, "error") == 0) {
      char prop_name[64];
      snprintf(prop_name, sizeof(prop_name), "_on_%s", event_name);
      JS_SetPropertyStr(ctx, this_val, prop_name, JS_DupValue(ctx, argv[1]));
    }
    JS_FreeCString(ctx, event_name);
  }

  return JS_UNDEFINED;
}

/* ========================================================================
 * TLS server data path (installed into the net layer via g_net_tls_hooks).
 * A TLSConn wraps an OpenSSL SSL object with memory BIOs; libuv moves raw
 * bytes, OpenSSL does the crypto. This keeps TLS out of the net layer's
 * event loop internals while providing a real TLS handshake and encryption.
 * ======================================================================== */
static void https_install_tls_hooks(void);

typedef struct TLSConn {
  JSContext* ctx;
  JSNetConnection* conn;      /* net connection (for uv_write / socket_obj) */
  void* ssl;                  /* SSL* */
  void* rbio;                 /* BIO* inbound ciphertext */
  void* wbio;                 /* BIO* outbound ciphertext */
  bool handshake_done;
  bool client_mode;           /* SSL_set_connect_state: client handshake */
  JSValue host_name;          /* owned string: SNI / 'secureConnect' arg */
} TLSConn;

/* Pending ciphertext write: free buffer + uv_write request on completion. */
typedef struct {
  uv_write_t req;
  char* buf;
} TLSWriteReq;

static void tls_uv_write_complete(uv_write_t* req, int status) {
  TLSWriteReq* wr = (TLSWriteReq*)req;
  (void)status;
  free(wr->buf);
  free(wr);
}

/* Drain all pending outbound ciphertext from wbio to the TCP socket. */
static int tls_flush_wbio(TLSConn* tc) {
  long pending = ssl_funcs.BIO_ctrl_pending(tc->wbio);
  if (pending <= 0) return 0;
  if (!tc->conn || tc->conn->destroyed) return -1;
  char* buf = (char*)malloc((size_t)pending);
  if (!buf) return -1;
  int got = ssl_funcs.BIO_read(tc->wbio, buf, (int)pending);
  if (got <= 0) { free(buf); return 0; }
  TLSWriteReq* wr = (TLSWriteReq*)malloc(sizeof(TLSWriteReq));
  if (!wr) { free(buf); return -1; }
  wr->buf = buf;
  uv_buf_t uvbuf = uv_buf_init(buf, (unsigned int)got);
  int r = uv_write(&wr->req, (uv_stream_t*)&tc->conn->handle, &uvbuf, 1, tls_uv_write_complete);
  if (r < 0) { free(buf); free(wr); return -1; }
  return 0;
}

/* tls_wrap: create SSL + memory BIOs for an accepted connection. */
static void* https_tls_wrap(JSContext* ctx, void* ssl_ctx, int fd, bool server,
                            JSValue js_socket) {
  (void)fd; (void)server;
  if (!load_ssl_functions()) return NULL;
  if (!ssl_funcs.SSL_new || !ssl_funcs.BIO_new || !ssl_funcs.SSL_set_bio) return NULL;

  TLSConn* tc = (TLSConn*)js_malloc(ctx, sizeof(TLSConn));
  if (!tc) return NULL;
  memset(tc, 0, sizeof(*tc));
  tc->ctx = ctx;
  tc->conn = JS_GetOpaque(js_socket, js_socket_class_id);
  tc->ssl = ssl_funcs.SSL_new(ssl_ctx);
  if (!tc->ssl) { js_free(ctx, tc); return NULL; }
  tc->rbio = ssl_funcs.BIO_new(ssl_funcs.BIO_s_mem());
  tc->wbio = ssl_funcs.BIO_new(ssl_funcs.BIO_s_mem());
  if (!tc->rbio || !tc->wbio) {
    if (tc->rbio) ssl_funcs.BIO_free(tc->rbio);
    if (tc->wbio) ssl_funcs.BIO_free(tc->wbio);
    ssl_funcs.SSL_free(tc->ssl);
    js_free(ctx, tc);
    return NULL;
  }
  /* SSL_set_bio takes ownership of both BIOs. */
  ssl_funcs.SSL_set_bio(tc->ssl, tc->rbio, tc->wbio);
  SSL_set_accept_state(tc->ssl);
  return tc;
}

/* tls_handshake: drive a server handshake from the memory BIOs. */
static int https_tls_handshake(void* handle) {
  TLSConn* tc = (TLSConn*)handle;
  if (!tc || !tc->ssl) return -1;
  int r = ssl_funcs.SSL_accept(tc->ssl);  /* with mem BIOs, returns WANT_READ */
  tls_flush_wbio(tc);
  if (r == 1) tc->handshake_done = true;
  return r == 1 ? 0 : -1;  /* -1 means not done yet; handshake continues on data */
}

/* Feed ciphertext, emit plaintext 'data' events. */
static int https_tls_on_ciphertext(void* handle, const char* data, size_t len) {
  TLSConn* tc = (TLSConn*)handle;
  if (!tc || !tc->ssl) return -1;
  if (ssl_funcs.BIO_write(tc->rbio, data, (int)len) <= 0) return -1;

  /* Drive handshake if not complete. */
  if (!tc->handshake_done) {
    /* Client mode: SSL_connect drives the handshake; the first call also
     * queues the ClientHello in the wbio. Server mode uses SSL_accept. */
    int r = tc->client_mode ? ssl_funcs.SSL_connect(tc->ssl)
                            : ssl_funcs.SSL_accept(tc->ssl);
    tls_flush_wbio(tc);
    if (r == 1) {
      tc->handshake_done = true;
      conn_set_tls_ready:
      if (tc->conn) tc->conn->tls_ready = true;
      if (tc->client_mode && tc->conn && tc->conn->ctx) {
        /* Emit 'secureConnect' exactly like Node's TLSSocket once the
         * client handshake completes (JS awaits this event before using
         * the socket). */
        JSContext* jctx = tc->conn->ctx;
        JSValue emit = JS_GetPropertyStr(jctx, tc->conn->socket_obj, "emit");
        if (JS_IsFunction(jctx, emit)) {
          JSValue argv2[2] = {JS_NewString(jctx, "secureConnect"),
                              JS_DupValue(jctx, tc->host_name)};
          JSValue ret = JS_Call(jctx, emit, tc->conn->socket_obj, 2, argv2);
          JS_FreeValue(jctx, ret);
          JS_FreeValue(jctx, argv2[0]);
          JS_FreeValue(jctx, argv2[1]);
        }
        JS_FreeValue(jctx, emit);
      }
    } else {
      /* WANT_READ/WANT_WRITE: keep waiting for more tunnel bytes. Any other
       * SSL error (alert, certificate rejection, protocol mismatch) is fatal:
       * emit 'error' so callers awaiting 'secureConnect' do not hang. */
      int serr = ssl_funcs.SSL_get_error ? (int)ssl_funcs.SSL_get_error(tc->ssl, r) : -1;
      if (serr != 2 /*SSL_ERROR_WANT_READ*/ && serr != 3 /*SSL_ERROR_WANT_WRITE*/ &&
          tc->conn && tc->conn->ctx) {
        JSContext* jctx = tc->conn->ctx;
        JSValue emit = JS_GetPropertyStr(jctx, tc->conn->socket_obj, "emit");
        if (JS_IsFunction(jctx, emit)) {
          /* Build new Error("TLS handshake failed") via the global
           * constructor so instanceof/stack behave like a normal JS error. */
          JSValue g = JS_GetGlobalObject(jctx);
          JSValue ector = JS_GetPropertyStr(jctx, g, "Error");
          JSValue eargs[1] = {JS_NewString(jctx, "TLS handshake failed")};
          JSValue err = JS_IsConstructor(jctx, ector)
                            ? JS_CallConstructor(jctx, ector, 1, eargs)
                            : JS_DupValue(jctx, eargs[0]);
          JS_FreeValue(jctx, eargs[0]);
          JS_FreeValue(jctx, ector);
          JS_FreeValue(jctx, g);
          JSValue argv2[2] = {JS_NewString(jctx, "error"), err};
          JSValue ret = JS_Call(jctx, emit, tc->conn->socket_obj, 2, argv2);
          JS_FreeValue(jctx, ret);
          JS_FreeValue(jctx, argv2[0]);
        }
        JS_FreeValue(jctx, emit);
        return -1;
      }
      return 0;
    }
  }

  /* Decrypt all available plaintext records. */
  char buf[16384];
  JSContext* ctx = tc->ctx;
  for (;;) {
    int n = ssl_funcs.SSL_read(tc->ssl, buf, sizeof(buf));
    if (n > 0) {
      JSValue emit = JS_GetPropertyStr(ctx, tc->conn->socket_obj, "emit");
      if (JS_IsFunction(ctx, emit)) {
        JSValue data_val = JS_NewArrayBufferCopy(ctx, (const uint8_t*)buf, (size_t)n);
        JSValue args[2] = {JS_NewString(ctx, "data"), data_val};
        JSValue ret = JS_Call(ctx, emit, tc->conn->socket_obj, 2, args);
        JS_FreeValue(ctx, ret);
        JS_FreeValue(ctx, args[0]);
        JS_FreeValue(ctx, args[1]);
      }
      JS_FreeValue(ctx, emit);
      continue;
    }
    break;  /* WANT_READ / EOF / error */
  }
  tls_flush_wbio(tc);  /* ACK/alert/renegotiation output */
  return 0;
}

/* Encrypt plaintext and send ciphertext. */
static int https_tls_write_plaintext(void* handle, const char* data, size_t len) {
  TLSConn* tc = (TLSConn*)handle;
  if (!tc || !tc->ssl) return -1;
  size_t off = 0;
  while (off < len) {
    int n = ssl_funcs.SSL_write(tc->ssl, data + off, (int)(len - off));
    if (n <= 0) return -1;
    off += (size_t)n;
  }
  return tls_flush_wbio(tc);
}

static void https_tls_free(void* handle) {
  TLSConn* tc = (TLSConn*)handle;
  if (!tc) return;
  if (tc->ssl) ssl_funcs.SSL_free(tc->ssl);  /* also frees the BIOs */
  if (tc->ctx && !JS_IsUndefined(tc->host_name)) {
    JS_FreeValue(tc->ctx, tc->host_name);
    tc->host_name = JS_UNDEFINED;
  }
  js_free(tc->ctx, tc);
}

/* Create a client-mode TLSConn over an already-connected net socket (the
 * CONNECT tunnel case): SSL_set_connect_state + SNI, first handshake output
 * flushed to the raw socket. Returns the opaque TLS handle or NULL.
 * alpn_wire is the prebuilt ALPN wire list ([len]name...), may be NULL. */
void* jsrt_https_tls_connect_client(JSContext* ctx, JSValue js_socket,
                                    const char* servername,
                                    const uint8_t* alpn_wire,
                                    size_t alpn_len) {
  /* The net-layer TLS hooks are installed lazily by createServer; a pure
   * client (tls.connect over a CONNECT tunnel) never triggers that path, so
   * make sure they are present before wiring conn->tls. */
  https_install_tls_hooks();
  if (!load_ssl_functions()) return NULL;
  if (!ssl_funcs.TLS_client_method || !ssl_funcs.SSL_new || !ssl_funcs.SSL_set_bio) return NULL;

  JSNetConnection* conn = JS_GetOpaque(js_socket, js_socket_class_id);
  if (!conn) return NULL;

  TLSConn* tc = (TLSConn*)js_malloc(ctx, sizeof(TLSConn));
  if (!tc) return NULL;
  memset(tc, 0, sizeof(*tc));
  tc->ctx = ctx;
  tc->conn = conn;
  tc->client_mode = true;
  tc->host_name = JS_UNDEFINED;
  if (servername) {
    tc->host_name = JS_NewString(ctx, servername);
    if (JS_IsException(tc->host_name)) {
      tc->host_name = JS_UNDEFINED;
      https_tls_free(tc);
      return NULL;
    }
  }

  void* method = ssl_funcs.TLS_client_method();
  if (!method) {
    https_tls_free(tc);
    return NULL;
  }
  void* ssl_ctx = ssl_funcs.SSL_CTX_new(method);
  if (!ssl_ctx) {
    https_tls_free(tc);
    return NULL;
  }
  if (ssl_funcs.SSL_CTX_set_verify) {
    /* Client tunnels verify at the app layer today; keep handshake permissive
     * to match the existing fetch behavior until tls options are wired. */
    ssl_funcs.SSL_CTX_set_verify(ssl_ctx, 0, NULL);
  }
  tc->ssl = ssl_funcs.SSL_new(ssl_ctx);
  ssl_funcs.SSL_CTX_free(ssl_ctx); /* SSL_new() retained its own reference */
  if (!tc->ssl) {
    https_tls_free(tc);
    return NULL;
  }
  tc->rbio = ssl_funcs.BIO_new(ssl_funcs.BIO_s_mem());
  tc->wbio = ssl_funcs.BIO_new(ssl_funcs.BIO_s_mem());
  if (!tc->rbio || !tc->wbio) {
    https_tls_free(tc);
    return NULL;
  }
  ssl_funcs.SSL_set_bio(tc->ssl, tc->rbio, tc->wbio);
  SSL_set_connect_state((SSL*)tc->ssl);
  if (servername) {
    /* Direct OpenSSL call (node_https.c includes <openssl/ssl.h>); sets SNI
     * for the ClientHello. */
    SSL_set_tlsext_host_name((SSL*)tc->ssl, servername);
  }
  /* ALPN: prebuilt wire format ([len]name[len]name...). */
  if (alpn_wire && alpn_len > 0 && alpn_len <= 255) {
    SSL_set_alpn_protos((SSL*)tc->ssl, alpn_wire, (unsigned int)alpn_len);
  }
  /* Kick off the handshake: ClientHello lands in wbio; flush it to the
   * tunnel socket. The rest of the handshake runs in tls_on_ciphertext. */
  {
    int hr = ssl_funcs.SSL_connect(tc->ssl);
    tls_flush_wbio(tc);
    (void)hr; /* WANT_READ expected; handshake continues on ciphertext */
  }
  /* Install the TLS handle on the net connection: the read path routes
   * incoming tunnel ciphertext through tls_on_ciphertext only when
   * conn->tls is set (mirrors the server accept path). */
  conn->tls = tc;
  conn->tls_ready = false;
  return tc;
}

static void https_tls_free_ctx(void* ssl_ctx) {
  if (ssl_ctx && load_ssl_functions() && ssl_funcs.SSL_CTX_free) {
    ssl_funcs.SSL_CTX_free(ssl_ctx);
  }
}

/* Install the hooks once. */
static void https_install_tls_hooks(void) {
  g_net_tls_hooks.tls_wrap = https_tls_wrap;
  g_net_tls_hooks.tls_on_ciphertext = https_tls_on_ciphertext;
  g_net_tls_hooks.tls_write_plaintext = https_tls_write_plaintext;
  g_net_tls_hooks.tls_free = https_tls_free;
  g_net_tls_hooks.tls_handshake = https_tls_handshake;
  g_net_tls_hooks.tls_free_ctx = https_tls_free_ctx;
}

// https.createServer([options][, requestListener])
static JSValue js_https_create_server(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Parse options for certificates FIRST (before loading OpenSSL)
  JSValueConst options = JS_UNDEFINED;
  JSValueConst request_listener = JS_UNDEFINED;

  if (argc >= 1) {
    if (JS_IsObject(argv[0]) && !JS_IsFunction(ctx, argv[0])) {
      options = argv[0];
      if (argc >= 2 && JS_IsFunction(ctx, argv[1])) {
        request_listener = argv[1];
      }
    } else if (JS_IsFunction(ctx, argv[0])) {
      request_listener = argv[0];
    }
  }

  // Check for certificate requirements FIRST (consistent across platforms)
  if (JS_IsUndefined(options)) {
    JSValue error = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, error, "code", JS_NewString(ctx, "ENOCERT"));
    JS_SetPropertyStr(ctx, error, "message",
                      JS_NewString(ctx,
                                   "HTTPS server requires SSL certificate and private key. "
                                   "Please provide 'cert' and 'key' options in the first argument."));
    return JS_Throw(ctx, error);
  }

  // Check if cert and key are provided in options
  JSValue cert = JS_GetPropertyStr(ctx, options, "cert");
  JSValue key = JS_GetPropertyStr(ctx, options, "key");
  bool has_cert = false, has_key = false;
  jsrt_bytes_t cb = {0}, kb = {0};
  if (jsrt_to_bytes(ctx, &cb, cert) == 0 && cb.start) has_cert = true;
  if (jsrt_to_bytes(ctx, &kb, key) == 0 && kb.start) has_key = true;
  jsrt_bytes_free(ctx, &cb);
  jsrt_bytes_free(ctx, &kb);
  JS_FreeValue(ctx, cert);
  JS_FreeValue(ctx, key);

  if (!has_cert || !has_key) {
    JSValue error = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, error, "code", JS_NewString(ctx, "ENOCERT"));
    JS_SetPropertyStr(ctx, error, "message",
                      JS_NewString(ctx,
                                   "HTTPS server requires both 'cert' and 'key' options. "
                                   "Please provide valid certificate and private key as file paths or PEM strings."));
    return JS_Throw(ctx, error);
  }

  // Now load SSL functions (after certificate validation)
  if (!load_ssl_functions()) {
    JSValue error = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, error, "code", JS_NewString(ctx, "ENOSSL"));
    JS_SetPropertyStr(ctx, error, "message",
                      JS_NewString(ctx, "OpenSSL not available. Cannot create HTTPS server without SSL/TLS support."));
    return JS_Throw(ctx, error);
  }

  // Create SSL context
  void* ssl_method = ssl_funcs.TLS_server_method();
  if (!ssl_method) {
    return node_throw_error(ctx, NODE_ERR_INVALID_ARG_TYPE, "Failed to create SSL server method");
  }

  void* ssl_ctx = ssl_funcs.SSL_CTX_new(ssl_method);
  if (!ssl_ctx) {
    return node_throw_error(ctx, NODE_ERR_INVALID_ARG_TYPE, "Failed to create SSL context");
  }

  // Load certificates (we already validated they exist)
  if (!load_ssl_certificates(ssl_ctx, ctx, options)) {
    ssl_funcs.SSL_CTX_free(ssl_ctx);
    JSValue error = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, error, "code", JS_NewString(ctx, "ENOCERT"));
    JS_SetPropertyStr(ctx, error, "message",
                      JS_NewString(ctx,
                                   "Failed to load SSL certificate and/or private key. "
                                   "Please provide valid 'cert' and 'key' options as file paths or PEM strings."));
    return JS_Throw(ctx, error);
  }

  // Create HTTPS server object
  JSValue https_server = JS_NewObject(ctx);

  // Store SSL context (this is a simplified approach; in production you'd need proper resource management)
  JSValue ssl_ctx_ptr = JS_NewBigUint64(ctx, (uint64_t)(uintptr_t)ssl_ctx);
  JS_SetPropertyStr(ctx, https_server, "_ssl_ctx", ssl_ctx_ptr);

  // Get the HTTP module to create an underlying HTTP server
  JSValue http_module = JSRT_LoadNodeModuleCommonJS(ctx, "http");
  if (JS_IsException(http_module)) {
    ssl_funcs.SSL_CTX_free(ssl_ctx);
    return http_module;
  }

  JSValue create_server_fn = JS_GetPropertyStr(ctx, http_module, "createServer");
  if (!JS_IsFunction(ctx, create_server_fn)) {
    ssl_funcs.SSL_CTX_free(ssl_ctx);
    JS_FreeValue(ctx, http_module);
    JS_FreeValue(ctx, create_server_fn);
    return node_throw_error(ctx, NODE_ERR_INVALID_ARG_TYPE, "HTTP createServer function not available");
  }

  // Create underlying HTTP server with request listener
  JSValue http_args[1];
  int http_argc = 0;
  if (!JS_IsUndefined(request_listener)) {
    http_args[0] = request_listener;
    http_argc = 1;
  }

  JSValue http_server = JS_Call(ctx, create_server_fn, http_module, http_argc, http_args);
  if (JS_IsException(http_server)) {
    ssl_funcs.SSL_CTX_free(ssl_ctx);
    JS_FreeValue(ctx, http_module);
    JS_FreeValue(ctx, create_server_fn);
    return http_server;
  }

  // Store reference to underlying HTTP server
  JS_SetPropertyStr(ctx, https_server, "_http_server", JS_DupValue(ctx, http_server));

  // Wire the real TLS data path into the underlying net server: install hooks
  // and attach the SSL_CTX so accepted sockets are TLS-wrapped and handshaked.
  https_install_tls_hooks();
  if (jsrt_http_server_set_ssl(ctx, http_server, ssl_ctx) != 0) {
    JSRT_Debug("https.createServer: failed to attach SSL_CTX to net server");
  }

  // Add HTTPS-specific methods and properties
  // listen() method - enhanced to handle SSL
  JSValue listen_method = JS_GetPropertyStr(ctx, http_server, "listen");
  if (JS_IsFunction(ctx, listen_method)) {
    // Bind to the HTTP server: js_server_listen reads its opaque from `this`,
    // so calling it with https_server as `this` would fail. Bind once via JS.
    JSValue bind_fn = JS_GetPropertyStr(ctx, listen_method, "bind");
    if (JS_IsFunction(ctx, bind_fn)) {
      JSValue bound = JS_Call(ctx, bind_fn, listen_method, 1, &http_server);
      JS_SetPropertyStr(ctx, https_server, "listen", bound);  // transfers ref
    } else {
      JS_SetPropertyStr(ctx, https_server, "listen", JS_DupValue(ctx, listen_method));
    }
    JS_FreeValue(ctx, bind_fn);
  }

  // close() method, bound to the HTTP server (reads opaque from `this`).
  JSValue close_method = JS_GetPropertyStr(ctx, http_server, "close");
  if (JS_IsFunction(ctx, close_method)) {
    JSValue bind_fn = JS_GetPropertyStr(ctx, close_method, "bind");
    if (JS_IsFunction(ctx, bind_fn)) {
      JSValue bound = JS_Call(ctx, bind_fn, close_method, 1, &http_server);
      JS_SetPropertyStr(ctx, https_server, "close", bound);
    } else {
      JS_SetPropertyStr(ctx, https_server, "close", JS_DupValue(ctx, close_method));
    }
    JS_FreeValue(ctx, bind_fn);
  }

  // Copy (and bind) EventEmitter methods so listeners register on the HTTP
  // server, which is the object actually emitting 'request'/'listening'.
  const char* emitter_methods[] = {"on", "addListener", "emit", "once", "off",
                                   "removeListener", "removeAllListeners", "listenerCount", NULL};
  for (int i = 0; emitter_methods[i]; i++) {
    JSValue method = JS_GetPropertyStr(ctx, http_server, emitter_methods[i]);
    if (JS_IsFunction(ctx, method)) {
      JSValue bind_fn = JS_GetPropertyStr(ctx, method, "bind");
      if (JS_IsFunction(ctx, bind_fn)) {
        JSValue bound = JS_Call(ctx, bind_fn, method, 1, &http_server);
        JS_SetPropertyStr(ctx, https_server, emitter_methods[i], bound);
      } else {
        JS_SetPropertyStr(ctx, https_server, emitter_methods[i], JS_DupValue(ctx, method));
      }
      JS_FreeValue(ctx, bind_fn);
    }
    JS_FreeValue(ctx, method);
  }

  // address() method, bound to the HTTP server.
  JSValue address_method = JS_GetPropertyStr(ctx, http_server, "address");
  if (JS_IsFunction(ctx, address_method)) {
    JSValue bind_fn = JS_GetPropertyStr(ctx, address_method, "bind");
    if (JS_IsFunction(ctx, bind_fn)) {
      JSValue bound = JS_Call(ctx, bind_fn, address_method, 1, &http_server);
      JS_SetPropertyStr(ctx, https_server, "address", bound);
    }
    JS_FreeValue(ctx, bind_fn);
  }
  JS_FreeValue(ctx, address_method);

  // Set HTTPS-specific properties
  JS_SetPropertyStr(ctx, https_server, "listening", JS_FALSE);
  JS_SetPropertyStr(ctx, https_server, "_connections", JS_NewInt32(ctx, 0));
  JS_SetPropertyStr(ctx, https_server, "_handle", JS_NULL);

  // Note: In a complete implementation, we would need to:
  // 1. Intercept the HTTP server's connection handling
  // 2. Wrap each incoming connection with SSL
  // 3. Handle SSL handshake before processing HTTP requests
  // 4. Manage SSL connection lifecycle properly
  //
  // For now, this provides the basic structure and SSL context setup

  JS_FreeValue(ctx, http_module);
  JS_FreeValue(ctx, create_server_fn);
  JS_FreeValue(ctx, listen_method);
  JS_FreeValue(ctx, close_method);
  JS_FreeValue(ctx, http_server);

  return https_server;
}

// https.request(url[, options][, callback])
static JSValue js_https_request(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return node_throw_error(ctx, NODE_ERR_MISSING_ARGS, "https.request requires a URL or options");
  }

  // Enhanced HTTPS request with connection pooling and keep-alive support
  JSValue request_obj = JS_NewObject(ctx);

  // Parse request options and URL
  char hostname_buffer[256] = "localhost";
  char path_buffer[1024] = "/";
  int port_num = 443;
  bool keep_alive = true;  // Default to keep-alive
  JSValueConst callback = JS_UNDEFINED;

  if (JS_IsString(argv[0])) {
    JS_SetPropertyStr(ctx, request_obj, "url", JS_DupValue(ctx, argv[0]));
    // Parse URL for hostname, port, path (simplified parsing)
    const char* url_str = JS_ToCString(ctx, argv[0]);
    if (url_str) {
      // Basic URL parsing (https://hostname:port/path)
      if (strncmp(url_str, "https://", 8) == 0) {
        const char* after_proto = url_str + 8;
        const char* path_start = strchr(after_proto, '/');
        const char* port_start = strchr(after_proto, ':');

        if (path_start) {
          strncpy(path_buffer, path_start, sizeof(path_buffer) - 1);
          path_buffer[sizeof(path_buffer) - 1] = '\0';
        }

        if (port_start && (!path_start || port_start < path_start)) {
          port_num = atoi(port_start + 1);
          size_t hostname_len = port_start - after_proto;
          if (hostname_len < sizeof(hostname_buffer)) {
            strncpy(hostname_buffer, after_proto, hostname_len);
            hostname_buffer[hostname_len] = '\0';
          }
        } else {
          size_t hostname_len = path_start ? (path_start - after_proto) : strlen(after_proto);
          if (hostname_len < sizeof(hostname_buffer)) {
            strncpy(hostname_buffer, after_proto, hostname_len);
            hostname_buffer[hostname_len] = '\0';
          }
        }
      }
      JS_FreeCString(ctx, url_str);
    }

    if (argc >= 2) {
      if (JS_IsObject(argv[1]) && !JS_IsFunction(ctx, argv[1])) {
        // Options object provided
        JSValue ka = JS_GetPropertyStr(ctx, argv[1], "keepAlive");
        if (JS_IsBool(ka)) {
          keep_alive = JS_ToBool(ctx, ka);
        }
        JS_FreeValue(ctx, ka);

        if (argc >= 3 && JS_IsFunction(ctx, argv[2])) {
          callback = argv[2];
        }
      } else if (JS_IsFunction(ctx, argv[1])) {
        callback = argv[1];
      }
    }
  } else if (JS_IsObject(argv[0])) {
    // Extract options from object
    JSValue hostname = JS_GetPropertyStr(ctx, argv[0], "hostname");
    JSValue port = JS_GetPropertyStr(ctx, argv[0], "port");
    JSValue path = JS_GetPropertyStr(ctx, argv[0], "path");
    JSValue ka = JS_GetPropertyStr(ctx, argv[0], "keepAlive");

    if (JS_IsString(hostname)) {
      const char* hostname_str = JS_ToCString(ctx, hostname);
      if (hostname_str) {
        strncpy(hostname_buffer, hostname_str, sizeof(hostname_buffer) - 1);
        hostname_buffer[sizeof(hostname_buffer) - 1] = '\0';
        JS_FreeCString(ctx, hostname_str);
      }
    }

    if (JS_IsNumber(port)) {
      JS_ToInt32(ctx, &port_num, port);
    }

    if (JS_IsString(path)) {
      const char* path_str = JS_ToCString(ctx, path);
      if (path_str) {
        strncpy(path_buffer, path_str, sizeof(path_buffer) - 1);
        path_buffer[sizeof(path_buffer) - 1] = '\0';
        JS_FreeCString(ctx, path_str);
      }
    }

    if (JS_IsBool(ka)) {
      keep_alive = JS_ToBool(ctx, ka);
    }

    // Build URL string
    char url_buffer[1024];
    snprintf(url_buffer, sizeof(url_buffer), "https://%s:%d%s", hostname_buffer, port_num, path_buffer);
    JS_SetPropertyStr(ctx, request_obj, "url", JS_NewString(ctx, url_buffer));

    JS_FreeValue(ctx, hostname);
    JS_FreeValue(ctx, port);
    JS_FreeValue(ctx, path);
    JS_FreeValue(ctx, ka);

    if (argc >= 2 && JS_IsFunction(ctx, argv[1])) {
      callback = argv[1];
    }
  }

  // Try to get a pooled connection
  https_connection_t* conn = get_pooled_connection(hostname_buffer, port_num, keep_alive);

  // Store connection info in request object
  JS_SetPropertyStr(ctx, request_obj, "_hostname", JS_NewString(ctx, hostname_buffer));
  JS_SetPropertyStr(ctx, request_obj, "_port", JS_NewInt32(ctx, port_num));
  JS_SetPropertyStr(ctx, request_obj, "_keepAlive", JS_NewBool(ctx, keep_alive));

  if (conn) {
    JSValue conn_ref = JS_NewBigUint64(ctx, (uint64_t)(uintptr_t)conn);
    JS_SetPropertyStr(ctx, request_obj, "_connection", conn_ref);
    JS_SetPropertyStr(ctx, request_obj, "_pooled", JS_TRUE);
  } else {
    JS_SetPropertyStr(ctx, request_obj, "_pooled", JS_FALSE);
  }

  // Add enhanced HTTP methods to the request object
  JS_SetPropertyStr(ctx, request_obj, "write", JS_NewCFunction(ctx, js_https_request_write, "write", 1));
  JS_SetPropertyStr(ctx, request_obj, "end", JS_NewCFunction(ctx, js_https_request_end, "end", 1));
  JS_SetPropertyStr(ctx, request_obj, "on", JS_NewCFunction(ctx, js_https_request_on, "on", 2));

  // Store callback if provided
  if (!JS_IsUndefined(callback)) {
    JS_SetPropertyStr(ctx, request_obj, "_on_response", JS_DupValue(ctx, callback));
  }

  // Set additional properties for Node.js compatibility
  JS_SetPropertyStr(ctx, request_obj, "method", JS_NewString(ctx, "GET"));
  JS_SetPropertyStr(ctx, request_obj, "headers", JS_NewObject(ctx));
  JS_SetPropertyStr(ctx, request_obj, "path", JS_NewString(ctx, path_buffer));

  return request_obj;
}

// https.get(url[, options][, callback]) - convenience method
static JSValue js_https_get(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // https.get is just https.request with method: 'GET' and auto-call to end()

  if (argc < 1) {
    return node_throw_error(ctx, NODE_ERR_MISSING_ARGS, "https.get requires a URL or options");
  }

  // Call https.request to create the request
  JSValue request = js_https_request(ctx, this_val, argc, argv);
  if (JS_IsException(request)) {
    return request;
  }

  // Auto-call end() method to send the request
  JSValue end_method = JS_GetPropertyStr(ctx, request, "end");
  if (JS_IsFunction(ctx, end_method)) {
    JSValue result = JS_Call(ctx, end_method, request, 0, NULL);
    JS_FreeValue(ctx, result);
  }
  JS_FreeValue(ctx, end_method);

  return request;
}

// Initialize node:https module for CommonJS
JSValue JSRT_InitNodeHttps(JSContext* ctx) {
  JSValue https_obj = JS_NewObject(ctx);

  // Core HTTPS functions
  JS_SetPropertyStr(ctx, https_obj, "createServer", JS_NewCFunction(ctx, js_https_create_server, "createServer", 2));
  JS_SetPropertyStr(ctx, https_obj, "request", JS_NewCFunction(ctx, js_https_request, "request", 3));
  JS_SetPropertyStr(ctx, https_obj, "get", JS_NewCFunction(ctx, js_https_get, "get", 3));

  // Enhanced HTTPS Agent class with connection pooling
  JS_SetPropertyStr(ctx, https_obj, "Agent",
                    JS_NewCFunction2(ctx, js_https_agent_constructor, "Agent", 1, JS_CFUNC_constructor, 0));

  // Import HTTP constants and classes that also apply to HTTPS
  JSValue http_module = JSRT_LoadNodeModuleCommonJS(ctx, "http");
  if (!JS_IsException(http_module)) {
    // Copy HTTP constants to HTTPS
    JSValue methods = JS_GetPropertyStr(ctx, http_module, "METHODS");
    if (!JS_IsUndefined(methods)) {
      JS_SetPropertyStr(ctx, https_obj, "METHODS", JS_DupValue(ctx, methods));
    }
    JS_FreeValue(ctx, methods);

    JSValue status_codes = JS_GetPropertyStr(ctx, http_module, "STATUS_CODES");
    if (!JS_IsUndefined(status_codes)) {
      JS_SetPropertyStr(ctx, https_obj, "STATUS_CODES", JS_DupValue(ctx, status_codes));
    }
    JS_FreeValue(ctx, status_codes);
  }
  JS_FreeValue(ctx, http_module);

  // Enhanced global agent with connection pooling and keep-alive
  JSValue globalAgent = js_https_agent_constructor(ctx, JS_UNDEFINED, 0, NULL);
  JS_SetPropertyStr(ctx, globalAgent, "maxSockets", JS_NewInt32(ctx, 5));
  JS_SetPropertyStr(ctx, globalAgent, "maxFreeSockets", JS_NewInt32(ctx, 256));
  JS_SetPropertyStr(ctx, globalAgent, "keepAlive", JS_TRUE);
  JS_SetPropertyStr(ctx, globalAgent, "protocol", JS_NewString(ctx, "https:"));
  JS_SetPropertyStr(ctx, https_obj, "globalAgent", globalAgent);

  // Override https.request/get with a fetch-backed implementation.
  // The legacy native request here was a stub that never performed I/O;
  // Node's real https.request is what axios (http adapter) relies on.
  // jsrt's native fetch() is fully implemented (libuv + BoringSSL), so route
  // through it and adapt the Response into the ClientRequest/IncomingMessage
  // shape axios expects (incl. async-iterable response body).
  const char* fetch_glue =
      "(function(mod){\n"
      "  'use strict';\n"
      "  var F = (typeof fetch === 'function') ? fetch : globalThis.fetch;\n"
      "  function makeRequest(url, opts, cb){\n"
      "    if (typeof url === 'object' && url !== null){\n"
      "      cb = opts;                    // request(options, callback) form\n"
      "      opts = url; url = opts.href || opts.url;\n"
      "      if (!url){ var proto=opts.protocol||'https:', host=opts.hostname||opts.host||'localhost', po=(''+(opts.port||''))||'443', pa=opts.path||'/';\n"
      "        if (host.indexOf(':') >= 0 && host.lastIndexOf(':') > host.indexOf(':')) { /* bare IPv6: wrap */ host='['+host+']'; }\n"
      "        url = proto+'//'+host+((po && po!=='443' && po!=='80')?(':'+po):'')+pa; }\n"
      "    }\n"
      "    if (typeof opts === 'function'){ cb = opts; opts = {}; }\n"
      "    opts = opts || {};\n"
      "    if (!url) throw new TypeError('https.request requires a URL');\n"
      "    var headers = Object.assign({}, opts.headers||{});\n"
      "    var method = (opts.method||'GET').toUpperCase();\n"
      "    var listeners = {};\n"
      "    var destroyed = false;\n"
      "    var writeChunks = [];\n"
      "    var req = {\n"
      "      method: method, headers: headers,\n"
      "      // Node.js ClientRequest compatibility fields.\n"
      "      url: url,\n"
      "      _hostname: opts.hostname || (opts.host ? String(opts.host).split(':')[0] : undefined),\n"
      "      _port: Number(opts.port) || 443,\n"
      "      _keepAlive: opts.keepAlive === undefined ? true : !!opts.keepAlive,\n"
      "      _pooled: false,\n"
      "      // Node.js ClientRequest compatibility fields.\n"
      "      _hostname: opts.hostname || (opts.host ? String(opts.host).split(':')[0] : undefined),\n"
      "      _port: Number(opts.port) || 443,\n"
      "      _keepAlive: opts.keepAlive === undefined ? true : !!opts.keepAlive,\n"
      "      _pooled: false,\n"
      "      on: function(ev,fn){ (listeners[ev]=listeners[ev]||[]).push(fn); return this; },\n"
      "      once: function(ev,fn){ return this.on(ev,fn); },\n"
      "      off: function(ev,fn){ if(listeners[ev]) listeners[ev]=listeners[ev].filter(function(f){return f!==fn;}); return this; },\n"
      "      removeListener: function(ev,fn){ return this.off(ev,fn); },\n"
      "      setHeader: function(k,v){ headers[k]=v; return this; },\n"
      "      getHeader: function(k){ return headers[k]; },\n"
      "      removeHeader: function(k){ delete headers[k]; },\n"
      "      setTimeout: function(){ return this; },\n"
      "      setNoDelay: function(){ return this; },\n"
      "      setSocketKeepAlive: function(){ return this; },\n"
      "      write: function(chunk, enc){\n"
      "        if (destroyed) return false;\n"
      "        if (chunk !== undefined && chunk !== null) writeChunks.push(chunk);\n"
      "        return true;\n"
      "      },\n"
      "      abort: function(){ destroyed=true; return this; },\n"
      "      destroy: function(err){ destroyed=true; if(err) emit('error',err); return this; },\n"
      "      end: function(body){\n"
      "        if (destroyed) return this;\n"
      "        if (body !== undefined && body !== null) writeChunks.push(body);\n"
      "        var init = { method: method, headers: headers };\n"
      "        if (writeChunks.length){\n"
      "          if (writeChunks.length === 1 && typeof writeChunks[0] === 'string') init.body = writeChunks[0];\n"
      "          else if (writeChunks.length === 1 && typeof Buffer !== 'undefined' && Buffer.isBuffer && Buffer.isBuffer(writeChunks[0])) init.body = writeChunks[0];\n"
      "          else if (typeof Buffer !== 'undefined' && Buffer.concat) init.body = Buffer.concat(writeChunks.map(function(c){ return (typeof Buffer !== 'undefined' && Buffer.isBuffer && Buffer.isBuffer(c)) ? c : Buffer.from(String(c)); }));\n"
      "          else init.body = writeChunks.map(String).join('');\n"
      "        }\n"
      "        F(url, init).then(function(resp){\n"
      "          var h = {};\n"
      "          if (resp.headers && resp.headers.forEach) resp.headers.forEach(function(v,k){ if(k!=='content-encoding' && k!=='content-length') h[k]=v; });\n"
      "          var chunks = [];\n"
      "          var resListeners = {};\n"
      "          var reading = false;\n"
      "          var res = {\n"
      "            statusCode: resp.status, statusMessage: resp.statusText||'', headers: h,\n"
      "            on: function(ev,fn){ (resListeners[ev]=resListeners[ev]||[]).push(fn); if(ev==='data'&&reading&&chunks.length){ for(var i=0;i<chunks.length;i++) fn(chunks[i]); chunks=[]; } return this; },\n"
      "            once: function(ev,fn){ return this.on(ev,fn); },\n"
      "            off: function(){ return this; }, removeListener: function(){ return this; },\n"
      "            setEncoding: function(){ return this; }, resume: function(){ pump(); return this; },\n"
      "            pipe: function(dest){\n"
      "              /* Real pipe: forward every chunk (stream.pipeline/undici rely\n"
      "               * on this to move data; a no-op pipe silently drops data). */\n"
      "              this.on('data', function(c){ try{ dest.write(c); }catch(e){} });\n"
      "              this.on('end', function(){ try{ dest.end(); }catch(e){} });\n"
      "              this.on('error', function(e){ try{ dest.destroy && dest.destroy(e); }catch(_){} });\n"
      "              pump();\n"
      "              return dest;\n"
      "            },\n"
      "            destroy: function(err){ if(err) emitRes('error', err); doneReading=true; if(waiting){waiting(null);waiting=null;} return this; },\n"
      "            [Symbol.asyncIterator]: function(){\n"
      "              return { next: function(){ return new Promise(function(resolve){\n"
      "                (function step(){ pumpNext().then(function(c){ if(c!==null||doneReading) resolve(c===null?{done:true}:{done:false,value:c}); else setTimeout(step,0); }); })();\n"
      "              }); } };\n"
      "            }\n"
      "          };\n"
      "          function emitRes(ev,arg){ (resListeners[ev]||[]).forEach(function(f){ try{f(arg);}catch(e){} }); }\n"
      "          var queue=[], doneReading=false, waiting=null;\n"
      "          function pumpNext(){\n"
      "            if (queue.length) return Promise.resolve(queue.shift());\n"
      "            if (doneReading) return Promise.resolve(null);\n"
      "            return new Promise(function(resolve){ waiting=resolve; });\n"
      "          }\n"
      "          function pump(){\n"
      "            if (reading) return; reading=true;\n"
      "            var body = resp.body;\n"
      "            if (body && typeof body.getReader === 'function'){\n"
      "              var reader = body.getReader();\n"
      "              (function read(){\n"
      "                reader.read().then(function(r){\n"
      "                  if (r.done){ doneReading=true; emitRes('end'); if(waiting){waiting(null);waiting=null;} return; }\n"
      "                  var buf = (typeof Buffer!=='undefined' && Buffer.from) ? Buffer.from(r.value) : r.value;\n"
      "                  emitRes('data', buf);\n"
      "                  if (waiting){ waiting(buf); waiting=null; } else queue.push(buf);\n"
      "                  setTimeout(read,0);\n"
      "                }).catch(function(e){ emitRes('error',e); if(waiting){waiting(null);waiting=null;} });\n"
      "              })();\n"
      "            } else {\n"
      "              resp.text().then(function(t){\n"
      "                var buf = (typeof Buffer!=='undefined' && Buffer.from) ? Buffer.from(t,'utf8') : t;\n"
      "                emitRes('data', buf); if(waiting){waiting(buf);waiting=null;} else queue.push(buf);\n"
      "                doneReading=true; emitRes('end'); if(waiting){waiting(null);waiting=null;}\n"
      "              }).catch(function(e){ emitRes('error',e); });\n"
      "            }\n"
      "          }\n"
      "          if (cb) { try{cb(res);}catch(e){} }\n"
      "          pump();\n"
      "        }).catch(function(e){ emit('error', e); });\n"
      "        return this;\n"
      "      }\n"
      "    };\n"
      "    function emit(ev,arg){ (listeners[ev]||[]).forEach(function(f){ try{f(arg);}catch(e){} }); }\n"
      "    return req;\n"
      "  }\n"
      "  mod.request = makeRequest;\n"
      "  mod.get = function(u,o,cb){ return makeRequest(u,o,cb).end(); };\n"
      "  return mod;\n"
      "})";
  JSValue glue_factory = JS_Eval(ctx, fetch_glue, strlen(fetch_glue), "<jsrt:https-fetch-glue>", JS_EVAL_TYPE_GLOBAL);
  if (!JS_IsException(glue_factory)) {
    JSValue r = JS_Call(ctx, glue_factory, JS_UNDEFINED, 1, &https_obj);
    JS_FreeValue(ctx, r);
  } else {
    JS_FreeValue(ctx, glue_factory);
  }

  return https_obj;
}

// Initialize node:https module for ES modules
int js_node_https_init(JSContext* ctx, JSModuleDef* m) {
  JSValue https_module = JSRT_InitNodeHttps(ctx);

  // Export as default
  JS_SetModuleExport(ctx, m, "default", JS_DupValue(ctx, https_module));

  // Export individual functions and classes with proper memory management
  JSValue createServer = JS_GetPropertyStr(ctx, https_module, "createServer");
  JS_SetModuleExport(ctx, m, "createServer", JS_DupValue(ctx, createServer));
  JS_FreeValue(ctx, createServer);

  JSValue request = JS_GetPropertyStr(ctx, https_module, "request");
  JS_SetModuleExport(ctx, m, "request", JS_DupValue(ctx, request));
  JS_FreeValue(ctx, request);

  JSValue get = JS_GetPropertyStr(ctx, https_module, "get");
  JS_SetModuleExport(ctx, m, "get", JS_DupValue(ctx, get));
  JS_FreeValue(ctx, get);

  JSValue Agent = JS_GetPropertyStr(ctx, https_module, "Agent");
  JS_SetModuleExport(ctx, m, "Agent", JS_DupValue(ctx, Agent));
  JS_FreeValue(ctx, Agent);

  JSValue METHODS = JS_GetPropertyStr(ctx, https_module, "METHODS");
  JS_SetModuleExport(ctx, m, "METHODS", JS_DupValue(ctx, METHODS));
  JS_FreeValue(ctx, METHODS);

  JSValue STATUS_CODES = JS_GetPropertyStr(ctx, https_module, "STATUS_CODES");
  JS_SetModuleExport(ctx, m, "STATUS_CODES", JS_DupValue(ctx, STATUS_CODES));
  JS_FreeValue(ctx, STATUS_CODES);

  JSValue globalAgent = JS_GetPropertyStr(ctx, https_module, "globalAgent");
  JS_SetModuleExport(ctx, m, "globalAgent", JS_DupValue(ctx, globalAgent));
  JS_FreeValue(ctx, globalAgent);

  JS_FreeValue(ctx, https_module);

  return 0;
}