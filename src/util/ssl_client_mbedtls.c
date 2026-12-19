/**
 * mbedTLS backend for the jsrt SSL client abstraction.
 *
 * Drop-in replacement for ssl_client.c when built with -DJSRT_USE_MBEDTLS.
 * Provides the exact same public API (ssl_client.h) so callers (http/fetch.c,
 * fetch_static.c) need no changes. Uses mbedTLS 2.x/3.x APIs only.
 *
 * Design:
 *  - Process-level shared mbedtls_ssl_config (CA roots loaded once) mirrors the
 *    OpenSSL shared SSL_CTX optimisation.
 *  - Each client holds a heap struct with mbedtls_ssl_context, a bio file-descriptor
 *    context and (for the shared config) no per-connection CA load.
 *  - Custom bio callbacks read/write the socket fd directly, returning
 *    MBEDTLS_ERR_SSL_WANT_READ / WANT_WRITE on EAGAIN so the blocking handshake
 *    path (run on the libuv threadpool by fetch.c) works with timeouts set on
 *    the socket by the caller.
 */

#include "ssl_client.h"
#include "debug.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

#include <mbedtls/ssl.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/x509_crt.h>
#include <mbedtls/entropy.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/error.h>
#include <mbedtls/platform.h>
#include <mbedtls/version.h>

#ifndef _WIN32
#include <sys/socket.h>
#include <unistd.h>
#else
#include <winsock2.h>
#define read(fd, buf, n) recv((fd), (buf), (n), 0)
#define write(fd, buf, n) send((fd), (buf), (n), 0)
#endif

// Per-client state carried in jsrt_ssl_client_t::ssl (void*).
typedef struct {
  mbedtls_ssl_context ssl;
  int fd;
  bool owns_config;
} mbedtls_conn_t;

static mbedtls_ssl_config* g_shared_config = NULL;
static mbedtls_entropy_context g_entropy;
static mbedtls_ctr_drbg_context g_ctr_drbg;
static mbedtls_x509_crt g_ca_root;
static bool g_ssl_initialized = false;
static bool g_seed_ctx_initialized = false;
static uv_mutex_t g_ssl_mutex;
static bool g_ssl_mutex_initialized = false;

// ---------------------------------------------------------------------------
// BIO callbacks: raw fd read/write with WANT_READ/WANT_WRITE on EAGAIN.
// ---------------------------------------------------------------------------
static int bio_send(void* ctx, const unsigned char* buf, size_t len) {
  mbedtls_conn_t* conn = (mbedtls_conn_t*)ctx;
  int n = (int)write(conn->fd, buf, len);
  if (n < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
      return MBEDTLS_ERR_SSL_WANT_WRITE;
    return MBEDTLS_ERR_NET_SEND_FAILED;
  }
  return n;
}

static int bio_recv(void* ctx, unsigned char* buf, size_t len) {
  mbedtls_conn_t* conn = (mbedtls_conn_t*)ctx;
  int n = (int)read(conn->fd, buf, len);
  if (n < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
      return MBEDTLS_ERR_SSL_WANT_READ;
    return MBEDTLS_ERR_NET_RECV_FAILED;
  }
  return n;  // 0 == EOF, mbedTLS treats as connection closed
}

static void log_mbedtls_error(const char* where, int ret) {
  char buf[256];
  mbedtls_strerror(ret, buf, sizeof(buf));
  JSRT_Debug("SSL_Client(mbedTLS): %s: -0x%04x: %s", where, (unsigned)(-ret), buf);
}

// ---------------------------------------------------------------------------
// Global init/cleanup
// ---------------------------------------------------------------------------
bool jsrt_ssl_global_init(void) {
  if (g_ssl_initialized) return true;
  if (!g_ssl_mutex_initialized) {
    uv_mutex_init(&g_ssl_mutex);
    g_ssl_mutex_initialized = true;
  }

  uv_mutex_lock(&g_ssl_mutex);
  do {
    // Seed the deterministic random generator from the OS entropy source.
    mbedtls_entropy_init(&g_entropy);
    mbedtls_ctr_drbg_init(&g_ctr_drbg);
    g_seed_ctx_initialized = true;
    const char* pers = "jsrt_ssl_client";
    int ret = mbedtls_ctr_drbg_seed(&g_ctr_drbg, mbedtls_entropy_func, &g_entropy,
                                    (const unsigned char*)pers, strlen(pers));
    if (ret != 0) { log_mbedtls_error("ctr_drbg_seed", ret); break; }

    // Shared config: TLS client defaults, verify none (matches OpenSSL backend).
    g_shared_config = (mbedtls_ssl_config*)calloc(1, sizeof(mbedtls_ssl_config));
    if (!g_shared_config) break;
    mbedtls_ssl_config_init(g_shared_config);
    ret = mbedtls_ssl_config_defaults(g_shared_config, MBEDTLS_SSL_IS_CLIENT,
                                      MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    if (ret != 0) { log_mbedtls_error("config_defaults", ret); break; }

    // Load default CA bundle where available (best-effort; verification is off).
    mbedtls_x509_crt_init(&g_ca_root);
    const char* ca_paths[] = {
      "/etc/ssl/certs/ca-certificates.crt",        // Debian/Ubuntu/Android
      "/etc/pki/tls/certs/ca-bundle.crt",          // RHEL/Fedora
      "/etc/ssl/cert.pem",                          // macOS
      NULL
    };
    for (int i = 0; ca_paths[i]; i++) {
      int cr = mbedtls_x509_crt_parse_file(&g_ca_root, ca_paths[i]);
      if (cr == 0) {
        mbedtls_ssl_conf_ca_chain(g_shared_config, &g_ca_root, NULL);
        break;
      }
    }
    mbedtls_ssl_conf_authmode(g_shared_config, MBEDTLS_SSL_VERIFY_NONE);
    mbedtls_ssl_conf_rng(g_shared_config, mbedtls_ctr_drbg_random, &g_ctr_drbg);

    g_ssl_initialized = true;
    JSRT_Debug("SSL_Client: mbedTLS %s initialized", MBEDTLS_VERSION_STRING);
  } while (0);
  uv_mutex_unlock(&g_ssl_mutex);
  return g_ssl_initialized;
}

void jsrt_ssl_global_cleanup(void) {
  if (!g_ssl_initialized) return;
  uv_mutex_lock(&g_ssl_mutex);
  if (g_shared_config) {
    mbedtls_ssl_config_free(g_shared_config);
    free(g_shared_config);
    g_shared_config = NULL;
  }
  mbedtls_x509_crt_free(&g_ca_root);
  if (g_seed_ctx_initialized) {
    mbedtls_ctr_drbg_free(&g_ctr_drbg);
    mbedtls_entropy_free(&g_entropy);
    g_seed_ctx_initialized = false;
  }
  uv_mutex_unlock(&g_ssl_mutex);
  g_ssl_initialized = false;
  if (g_ssl_mutex_initialized) {
    uv_mutex_destroy(&g_ssl_mutex);
    g_ssl_mutex_initialized = false;
  }
}

jsrt_ssl_functions_t* jsrt_ssl_get_functions(void) {
  // mbedTLS backend exposes no OpenSSL-style function table; callers use the
  // high-level jsrt_ssl_client_* API only.
  return NULL;
}

bool jsrt_ssl_is_available(void) { return g_ssl_initialized; }

jsrt_ssl_client_t* jsrt_ssl_client_new(void) {
  if (!g_ssl_initialized) return NULL;
  jsrt_ssl_client_t* client = (jsrt_ssl_client_t*)calloc(1, sizeof(jsrt_ssl_client_t));
  if (!client) return NULL;
  client->ssl_funcs = NULL;
  client->owns_ssl_ctx = false;
  return client;
}

void jsrt_ssl_client_free(jsrt_ssl_client_t* client) {
  if (!client) return;
  if (client->ssl) {
    mbedtls_conn_t* conn = (mbedtls_conn_t*)client->ssl;
    mbedtls_ssl_close_notify(&conn->ssl);
    mbedtls_ssl_free(&conn->ssl);
    free(conn);
    client->ssl = NULL;
  }
  if (client->ssl_ctx && client->owns_ssl_ctx) {
    mbedtls_ssl_config* cfg = (mbedtls_ssl_config*)client->ssl_ctx;
    mbedtls_ssl_config_free(cfg);
    free(cfg);
    client->ssl_ctx = NULL;
  }
  if (client->alpn_list) free(client->alpn_list);
  free(client);
}

int jsrt_ssl_client_setup(jsrt_ssl_client_t* client, int sockfd, const char* hostname) {
  if (!client) return -1;

  // Use the shared config by default. ALPN is a config-level setting in
  // mbedTLS 2.x, so when a per-client ALPN list is requested we build a
  // private config to avoid mutating the shared one used by fetch/h1.
  uv_mutex_lock(&g_ssl_mutex);
  client->ssl_ctx = g_shared_config;
  client->owns_ssl_ctx = false;
  uv_mutex_unlock(&g_ssl_mutex);

  if (client->alpn_list) {
    mbedtls_ssl_config* priv = (mbedtls_ssl_config*)calloc(1, sizeof(mbedtls_ssl_config));
    if (priv) {
      mbedtls_ssl_config_init(priv);
      int ret = mbedtls_ssl_config_defaults(priv, MBEDTLS_SSL_IS_CLIENT,
                                            MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
      if (ret == 0) {
        mbedtls_ssl_conf_ca_chain(priv, &g_ca_root, NULL);
        mbedtls_ssl_conf_authmode(priv, MBEDTLS_SSL_VERIFY_NONE);
        mbedtls_ssl_conf_rng(priv, mbedtls_ctr_drbg_random, &g_ctr_drbg);
        const char* alpn[2] = {client->alpn_list, NULL};
        if (mbedtls_ssl_conf_alpn_protocols(priv, alpn) == 0) {
          client->ssl_ctx = priv;
          client->owns_ssl_ctx = true;  // freed in jsrt_ssl_client_free
        } else {
          mbedtls_ssl_config_free(priv);
          free(priv);
        }
      } else {
        mbedtls_ssl_config_free(priv);
        free(priv);
      }
    }
  }

  mbedtls_conn_t* conn = (mbedtls_conn_t*)calloc(1, sizeof(mbedtls_conn_t));
  if (!conn) return -1;
  conn->fd = sockfd;
  mbedtls_ssl_init(&conn->ssl);
  int ret = mbedtls_ssl_setup(&conn->ssl, (mbedtls_ssl_config*)client->ssl_ctx);
  if (ret != 0) {
    log_mbedtls_error("ssl_setup", ret);
    mbedtls_ssl_free(&conn->ssl);
    free(conn);
    client->ssl_ctx = NULL;
    return -1;
  }
  mbedtls_ssl_set_bio(&conn->ssl, conn, bio_send, bio_recv, NULL);
  if (hostname) mbedtls_ssl_set_hostname(&conn->ssl, hostname);
  client->ssl = conn;
  client->initialized = true;
  return 0;
}

int jsrt_ssl_client_handshake(jsrt_ssl_client_t* client) {
  if (!client || !client->ssl) return -1;
  mbedtls_conn_t* conn = (mbedtls_conn_t*)client->ssl;
  int ret = mbedtls_ssl_handshake(&conn->ssl);
  if (ret == 0) return 1;
  if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE)
    return 0;  // would block
  log_mbedtls_error("handshake", ret);
  return 0;
}

int jsrt_ssl_client_read(jsrt_ssl_client_t* client, void* buf, int len) {
  if (!client || !client->ssl) return -1;
  mbedtls_conn_t* conn = (mbedtls_conn_t*)client->ssl;
  int ret = mbedtls_ssl_read(&conn->ssl, (unsigned char*)buf, (size_t)len);
  if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE)
    return -1;
  return ret;
}

int jsrt_ssl_client_write(jsrt_ssl_client_t* client, const void* buf, int len) {
  if (!client || !client->ssl) return -1;
  mbedtls_conn_t* conn = (mbedtls_conn_t*)client->ssl;
  int ret = mbedtls_ssl_write(&conn->ssl, (const unsigned char*)buf, (size_t)len);
  if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE)
    return -1;
  return ret;
}

int jsrt_ssl_client_shutdown(jsrt_ssl_client_t* client) {
  if (!client || !client->ssl) return -1;
  mbedtls_conn_t* conn = (mbedtls_conn_t*)client->ssl;
  return mbedtls_ssl_close_notify(&conn->ssl) == 0 ? 0 : -1;
}

int jsrt_ssl_client_set_alpn(jsrt_ssl_client_t* client, const char* alpn_list) {
  if (!client || !alpn_list) return -1;
  char* copy = (char*)calloc(1, strlen(alpn_list) + 2);
  if (!copy) return -1;
  strcpy(copy, alpn_list);
  copy[strlen(alpn_list)] = '\0';  // mbedTLS wants double-NULL terminated list
  if (client->alpn_list) free(client->alpn_list);
  client->alpn_list = copy;
  return 0;
}

const char* jsrt_ssl_client_get_alpn(jsrt_ssl_client_t* client) {
  if (!client || !client->ssl) return NULL;
  mbedtls_conn_t* conn = (mbedtls_conn_t*)client->ssl;
  const char* alpn = mbedtls_ssl_get_alpn_protocol(&conn->ssl);
  return alpn && alpn[0] ? alpn : NULL;
}
