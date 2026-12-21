#include "ssl_client.h"
#include "debug.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

// Global SSL state (shared between static and dynamic builds)
static jsrt_ssl_functions_t g_ssl_funcs;
static bool g_ssl_initialized = false;

// Process-level shared SSL_CTX. Creating an SSL_CTX per request is expensive
// (certificate store loading, etc.), so we create one shared context in
// jsrt_ssl_global_init() and reuse it across all connections.
//
// Thread-safety: the current runtime uses a single-threaded event loop, so
// sharing this context is safe for SSL_new() creation. However, the
// creation/teardown of g_shared_ssl_ctx itself must be guarded against
// concurrent access (e.g. if jsrt_ssl_global_cleanup is called while another
// thread is in jsrt_ssl_client_setup). We use a mutex to protect the
// create/destroy paths. SSL_new() from the shared context is safe without
// the lock (OpenSSL 1.1.0+ / BoringSSL contexts are thread-safe for SSL_new
// after initialization).
static uv_mutex_t g_ssl_ctx_mutex;
static bool g_ssl_ctx_mutex_initialized = false;
static void* g_shared_ssl_ctx = NULL;

/* Static OpenSSL build: directly use the statically linked functions
 * instead of dynamic loading via dlsym. */
#include <openssl/ssl.h>
#include <openssl/err.h>

bool jsrt_ssl_global_init(void) {
  if (g_ssl_initialized) {
    return true;
  }

  // Initialize the mutex that protects g_shared_ssl_ctx create/destroy.
  if (!g_ssl_ctx_mutex_initialized) {
    uv_mutex_init(&g_ssl_ctx_mutex);
    g_ssl_ctx_mutex_initialized = true;
  }

  // OpenSSL 3.x removed SSL_library_init and SSL_load_error_strings.
  // Use OPENSSL_init_ssl() instead, which handles both.
  g_ssl_funcs.SSL_library_init = NULL;
  g_ssl_funcs.SSL_load_error_strings = NULL;
  g_ssl_funcs.TLS_client_method = (void* (*)(void))TLS_client_method;
  g_ssl_funcs.SSL_CTX_new = (void* (*)(const void*))SSL_CTX_new;
  g_ssl_funcs.SSL_CTX_free = (void (*)(void*))SSL_CTX_free;
  g_ssl_funcs.SSL_new = (void* (*)(void*))SSL_new;
  g_ssl_funcs.SSL_free = (void (*)(void*))SSL_free;
  g_ssl_funcs.SSL_set_fd = (int (*)(void*, int))SSL_set_fd;
  g_ssl_funcs.SSL_connect = (int (*)(void*))SSL_connect;
  g_ssl_funcs.SSL_read = (int (*)(void*, void*, int))SSL_read;
  g_ssl_funcs.SSL_write = (int (*)(void*, const void*, int))SSL_write;
  g_ssl_funcs.SSL_shutdown = (int (*)(void*))SSL_shutdown;
  g_ssl_funcs.SSL_get_error = (int (*)(const void*, int))SSL_get_error;
  g_ssl_funcs.SSL_CTX_set_verify = (void (*)(void*, int, void*))SSL_CTX_set_verify;
  g_ssl_funcs.SSL_CTX_set_default_verify_paths =
      (int (*)(void*))SSL_CTX_set_default_verify_paths;
#ifdef OPENSSL_IS_BORINGSSL
  /* BoringSSL: SSL_CTX_ctrl and SSL_ctrl are not public API.
   * SSL_set_tlsext_host_name is a real function (not a macro). */
  g_ssl_funcs.SSL_CTX_ctrl = NULL;
  g_ssl_funcs.SSL_set_tlsext_host_name = (int (*)(void*, const char*))SSL_set_tlsext_host_name;
  g_ssl_funcs.SSL_ctrl = NULL;
#else
  g_ssl_funcs.SSL_CTX_ctrl = (long (*)(void*, int, long, void*))SSL_CTX_ctrl;
  // SSL_set_tlsext_host_name is a macro in OpenSSL 3.x (expands to SSL_ctrl).
  // Set to NULL; SNI is handled via SSL_ctrl in jsrt_ssl_client_setup.
  g_ssl_funcs.SSL_set_tlsext_host_name = NULL;
  g_ssl_funcs.SSL_ctrl = (long (*)(void*, int, long, void*))SSL_ctrl;
#endif

  // Initialize SSL library (OpenSSL 3.x way)
  OPENSSL_init_ssl(OPENSSL_INIT_LOAD_SSL_STRINGS, NULL);

  // Create the process-level shared SSL_CTX. This is an expensive operation
  // (loads the default CA paths and configures verification), so doing it once
  // here avoids repeating it on every request in jsrt_ssl_client_setup().
  // Guarded by mutex to prevent race with jsrt_ssl_global_cleanup().
  uv_mutex_lock(&g_ssl_ctx_mutex);
  void* method = g_ssl_funcs.TLS_client_method();
  if (method) {
    g_shared_ssl_ctx = g_ssl_funcs.SSL_CTX_new(method);
    if (g_shared_ssl_ctx) {
      if (g_ssl_funcs.SSL_CTX_set_default_verify_paths) {
        g_ssl_funcs.SSL_CTX_set_default_verify_paths(g_shared_ssl_ctx);
      }
      if (g_ssl_funcs.SSL_CTX_set_verify) {
        // mode 0 == SSL_VERIFY_NONE, matching previous per-request behavior.
        g_ssl_funcs.SSL_CTX_set_verify(g_shared_ssl_ctx, 0, NULL);
      }
    } else {
      JSRT_Debug("SSL_Client: Failed to create shared SSL context");
    }
  }
  uv_mutex_unlock(&g_ssl_ctx_mutex);

  g_ssl_initialized = true;
  JSRT_Debug("SSL_Client: SSL functions loaded (static OpenSSL)");
  return true;
}

// Shared functions (used by both static and dynamic builds)

void jsrt_ssl_global_cleanup(void) {
  if (g_ssl_initialized) {
    // Free the shared SSL_CTX before clearing the function pointers, since
    // freeing requires g_ssl_funcs.SSL_CTX_free to still be valid. Outstanding
    // clients that share this context must have been freed by the caller first.
    // Guarded by mutex to prevent race with jsrt_ssl_client_setup() which reads
    // g_shared_ssl_ctx. After cleanup, in-flight SSL connections that reference
    // the freed context must not call SSL_new on it — callers must drain first.
    uv_mutex_lock(&g_ssl_ctx_mutex);
    if (g_shared_ssl_ctx && g_ssl_funcs.SSL_CTX_free) {
      g_ssl_funcs.SSL_CTX_free(g_shared_ssl_ctx);
      g_shared_ssl_ctx = NULL;
    }
    uv_mutex_unlock(&g_ssl_ctx_mutex);
    memset(&g_ssl_funcs, 0, sizeof(g_ssl_funcs));
    g_ssl_initialized = false;
    if (g_ssl_ctx_mutex_initialized) {
      uv_mutex_destroy(&g_ssl_ctx_mutex);
      g_ssl_ctx_mutex_initialized = false;
    }
  }
}

jsrt_ssl_functions_t* jsrt_ssl_get_functions(void) {
  return g_ssl_initialized ? &g_ssl_funcs : NULL;
}

bool jsrt_ssl_is_available(void) {
  return g_ssl_initialized;
}

jsrt_ssl_client_t* jsrt_ssl_client_new(void) {
  if (!g_ssl_initialized) {
    return NULL;
  }

  jsrt_ssl_client_t* client = malloc(sizeof(jsrt_ssl_client_t));
  if (!client) {
    return NULL;
  }

  memset(client, 0, sizeof(jsrt_ssl_client_t));
  client->ssl_funcs = &g_ssl_funcs;
  // owns_ssl_ctx defaults to false (memset 0); set explicitly for clarity.
  // It is set to true in jsrt_ssl_client_setup only when a private context is
  // created (i.e. the shared context is unavailable).
  client->owns_ssl_ctx = false;

  return client;
}

void jsrt_ssl_client_free(jsrt_ssl_client_t* client) {
  if (!client) {
    return;
  }

  if (client->ssl) {
    if (client->ssl_funcs->SSL_shutdown) {
      client->ssl_funcs->SSL_shutdown(client->ssl);
    }
    if (client->ssl_funcs->SSL_free) {
      client->ssl_funcs->SSL_free(client->ssl);
    }
  }

  // Only free ssl_ctx when this client owns it. When the context is the
  // process-level shared SSL_CTX (owns_ssl_ctx == false), it is released once
  // in jsrt_ssl_global_cleanup().
  if (client->ssl_ctx && client->owns_ssl_ctx && client->ssl_funcs->SSL_CTX_free) {
    client->ssl_funcs->SSL_CTX_free(client->ssl_ctx);
  }
  if (client->alpn_list) free(client->alpn_list);

  free(client);
}

int jsrt_ssl_client_setup(jsrt_ssl_client_t* client, int sockfd, const char* hostname) {
  if (!client || !client->ssl_funcs) {
    return -1;
  }

  // Reuse the process-level shared SSL_CTX when available. SSL_CTX_new() is
  // expensive (it loads the certificate store and configures defaults), so
  // sharing it across connections is a significant per-request win. The shared
  // context is not freed here; it is owned by jsrt_ssl_global_cleanup().
  // Lock the mutex to prevent g_shared_ssl_ctx from being freed by a concurrent
  // jsrt_ssl_global_cleanup() call while we read/use it. SSL_new() itself is
  // thread-safe once the context exists.
  uv_mutex_lock(&g_ssl_ctx_mutex);
  if (g_shared_ssl_ctx) {
    client->ssl_ctx = g_shared_ssl_ctx;
    client->owns_ssl_ctx = false;
  }
  uv_mutex_unlock(&g_ssl_ctx_mutex);

  if (!client->ssl_ctx) {
    // Fallback: create a private context if the shared one was not initialized.
    void* method = client->ssl_funcs->TLS_client_method();
    if (!method) {
      JSRT_Debug("SSL_Client: Failed to get TLS client method");
      return -1;
    }

    client->ssl_ctx = client->ssl_funcs->SSL_CTX_new(method);
    if (!client->ssl_ctx) {
      JSRT_Debug("SSL_Client: Failed to create SSL context");
      return -1;
    }

    if (client->ssl_funcs->SSL_CTX_set_default_verify_paths) {
      client->ssl_funcs->SSL_CTX_set_default_verify_paths(client->ssl_ctx);
    }

    if (client->ssl_funcs->SSL_CTX_set_verify) {
      client->ssl_funcs->SSL_CTX_set_verify(client->ssl_ctx, 0, NULL);
    }
    client->owns_ssl_ctx = true;
  }

  client->ssl = client->ssl_funcs->SSL_new(client->ssl_ctx);
  if (!client->ssl) {
    JSRT_Debug("SSL_Client: Failed to create SSL connection");
    return -1;
  }

  if (client->ssl_funcs->SSL_set_fd(client->ssl, sockfd) != 1) {
    JSRT_Debug("SSL_Client: Failed to set SSL file descriptor");
    return -1;
  }

  // Set SNI hostname for TLS handshake
  if (hostname) {
    if (client->ssl_funcs->SSL_set_tlsext_host_name) {
      client->ssl_funcs->SSL_set_tlsext_host_name(client->ssl, hostname);
    } else if (client->ssl_funcs->SSL_ctrl) {
      // SSL_CTRL_SET_TLSEXT_HOSTNAME = 55, TLSEXT_NAMETYPE_host_name = 0
      client->ssl_funcs->SSL_ctrl(client->ssl, 55, 0, (void*)hostname);
    }
  }

  // Apply ALPN list (wire format: one byte length + protocol name) to this
  // connection. OpenSSL/BoringSSL both expose SSL_set_alpn_protos.
  if (client->alpn_list && client->ssl) {
    unsigned char wire[256];
    size_t n = strlen(client->alpn_list);
    if (n > 255) n = 255;
    wire[0] = (unsigned char)n;
    memcpy(wire + 1, client->alpn_list, n);
    int ar = SSL_set_alpn_protos((SSL*)client->ssl, wire, (unsigned int)(n + 1));
  }

  client->initialized = true;
  return 0;
}

int jsrt_ssl_client_handshake(jsrt_ssl_client_t* client) {
  if (!client || !client->initialized || !client->ssl) {
    return -1;
  }

  int result = client->ssl_funcs->SSL_connect(client->ssl);
  if (result == 1) {
    // Capture negotiated ALPN protocol for HTTP/2 clients.
    const unsigned char* alpn = NULL;
    unsigned char alpn_len = 0;
    SSL_get0_alpn_selected((SSL*)client->ssl, &alpn, &alpn_len);
    if (alpn && alpn_len > 0 && alpn_len < sizeof(client->alpn_selected)) {
      memcpy(client->alpn_selected, alpn, alpn_len);
      client->alpn_selected[alpn_len] = '\0';
    }
    return 1;
  }

  if (client->ssl_funcs->SSL_get_error) {
    int error = client->ssl_funcs->SSL_get_error(client->ssl, result);
    JSRT_Debug("SSL_Client: Handshake failed with error %d", error);
  }

  return 0;
}

int jsrt_ssl_client_read(jsrt_ssl_client_t* client, void* buf, int len) {
  if (!client || !client->ssl) {
    return -1;
  }

  int r = client->ssl_funcs->SSL_read(client->ssl, buf, len);
  if (r <= 0) {
    int e = SSL_get_error((SSL*)client->ssl, r);
    /* Map WANT_READ on memory-BIO exhaustion to 0 so callers treat it as
     * "no data right now" instead of a fatal error. */
    if (e == SSL_ERROR_WANT_READ) return -1;
  }
  return r;
}

int jsrt_ssl_client_write(jsrt_ssl_client_t* client, const void* buf, int len) {
  if (!client || !client->ssl) {
    return -1;
  }

  return client->ssl_funcs->SSL_write(client->ssl, buf, len);
}

int jsrt_ssl_client_shutdown(jsrt_ssl_client_t* client) {
  if (!client || !client->ssl) {
    return -1;
  }

  return client->ssl_funcs->SSL_shutdown(client->ssl);
}

/* --- Memory-BIO transport: libuv owns socket I/O (uv_read/uv_write) and
 * feeds ciphertext through these calls. This avoids the libuv one-watcher-
 * per-fd conflict that breaks uv_poll on a fd also owned by a uv_tcp_t
 * (observed: h2 TLS mode never received readable events after handshake).
 * The handshake itself still runs on the fd-BIO (blocking, thread pool);
 * after it completes, switch_transport() moves the SSL object onto memory
 * BIOs so libuv is the sole socket owner. Returns 0 on success. */
int jsrt_ssl_client_switch_to_memory_bio(jsrt_ssl_client_t* client) {
  if (!client || !client->ssl) return -1;
  BIO* rb = BIO_new(BIO_s_mem());
  BIO* wb = BIO_new(BIO_s_mem());
  if (!rb || !wb) { BIO_free(rb); BIO_free(wb); return -1; }
  SSL_set_bio((SSL*)client->ssl, rb, wb);
  return 0;
}

/* Take pending ciphertext bytes (TLS records to send). Caller frees. */
int jsrt_ssl_client_take_output(jsrt_ssl_client_t* client, char** out, int* out_len) {
  if (!client || !client->ssl || !out || !out_len) return -1;
  *out = NULL; *out_len = 0;
  BIO* wb = SSL_get_wbio((SSL*)client->ssl);
  if (!wb) return -1;
  long pending = BIO_ctrl_pending(wb);
  if (pending <= 0) return 0;
  char* buf = (char*)malloc((size_t)pending);
  if (!buf) return -1;
  int n = BIO_read(wb, buf, (int)pending);
  if (n <= 0) { free(buf); return -1; }
  *out = buf; *out_len = n;
  return 0;
}

/* Feed received ciphertext bytes into the SSL object (from uv_read). */
int jsrt_ssl_client_feed_ciphertext(jsrt_ssl_client_t* client, const char* data, int len) {
  if (!client || !client->ssl || !data || len <= 0) return -1;
  BIO* rb = SSL_get_rbio((SSL*)client->ssl);
  if (!rb) return -1;
  return BIO_write(rb, data, len) == len ? 0 : -1;
}

int jsrt_ssl_client_set_alpn(jsrt_ssl_client_t* client, const char* alpn_list) {
  if (!client || !alpn_list) return -1;
  if (client->alpn_list) free(client->alpn_list);
  client->alpn_list = strdup(alpn_list);
  if (!client->alpn_list) return -1;
  // OpenSSL: SSL_set_alpn_protos takes a wire-format list (len byte + string).
  // Applied per-connection in setup/handshake path below when ssl is created.
  return 0;
}

const char* jsrt_ssl_client_get_alpn(jsrt_ssl_client_t* client) {
  if (!client || !client->alpn_selected[0]) return NULL;
  return client->alpn_selected;
}
