#include "fetch.h"
#include "../node/dns/dns_fallback.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <io.h>
#define close closesocket
/* Windows sockets are non-blocking by default; fcntl() has no equivalent. */
#define fcntl(fd, cmd, ...) (0)
#define O_NONBLOCK 0
#define F_GETFL 0
#define F_SETFL 1
#define F_GETFD 2
#define F_SETFD 3
#define FD_CLOEXEC 1
#else
#include <fcntl.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif
#include <uv.h>
#include "../crypto/crypto.h"
#include "../util/debug.h"
#include "../util/dns_cache.h"
#include "../util/http_request.h"
#include "../util/jsutils.h"
#include "../util/ssl_client.h"
#include "../util/url_parser.h"
#include "../util/user_agent.h"
#include "parser.h"

typedef struct jsrt_header_entry {
  char* name;
  char* value;
  struct jsrt_header_entry* next;
} jsrt_header_entry_t;

typedef struct {
  JSRT_Runtime* rt;
  uv_tcp_t tcp_handle;
  uv_connect_t connect_req;
  uv_write_t write_req;
  uv_getaddrinfo_t dns_req;

  char* host;
  int port;
  char* path;
  char* method;
  char* body;
  size_t body_len;
  int is_https;

  // Proxy support: actual TCP connection target (may differ from host/port)
  char* connect_host;
  int connect_port;
  int use_proxy;  // 1 if using HTTP proxy

  jsrt_header_entry_t* headers;

  jsrt_http_parser_t* parser;

  char* request_buffer;
  size_t request_len;

  char* response_buffer;
  size_t response_size;
  size_t response_capacity;

  JSValue resolve_func;
  JSValue reject_func;

  int connection_closed;

  // SSL/TLS support
  jsrt_ssl_client_t* ssl_client;

  // Redirect support
  char* url;           // Full request URL, used to resolve relative redirects
  int redirect_count;  // Number of redirects followed so far

  // AbortSignal support (WHATWG Fetch: options.signal)
  JSValue abort_signal;       // The AbortSignal object (or null/undefined)
  JSValue abort_handler;      // The 'abort' event listener (a C function data)
  int abort_listener_added;   // 1 if the listener was registered on the signal
  int aborted;                // 1 if this fetch was aborted via the signal
  int abort_handle;           // handle id into g_abort_handles (0 = not registered)
  // NOTE: aborted is read by the HTTPS worker thread (https_work_cb) and
  // written by the main thread (fetch_abort_handler). Use __atomic builtins
  // for all accesses to guarantee visibility across threads. volatile alone
  // is insufficient on multi-core ARM/x86.
  int closing;                // 1 if uv_close has been called (prevent double-free)
  int tcp_initialized;        // 1 if uv_tcp_init was called (protect uv_is_closing)
  int freed;                  // 1 if fetch_context_free has been called (prevent double-free)
  int dns_pending;            // 1 while uv_getaddrinfo is in flight; on_resolve clears it
  int free_after_dns;         // 1 if free was requested while DNS pending; on_resolve frees ctx
  int settled;                // 1 once the promise was resolved/rejected (idempotent settle)

  // HTTPS worker-thread support: the entire SSL handshake + request write +
  // response read cycle is offloaded to a libuv worker thread via
  // uv_queue_work so the event loop is not blocked during concurrent fetches.
  uv_work_t work_req;
  volatile int work_started;  // 1 if uv_queue_work was called (protect work_req)
  int work_result;            // 0 = success, -1 = SSL/parsing failure
  int work_read_total;        // bytes read in work thread (for error messages)
  int saved_fd_flags;         // original fd flags (to restore non-blocking)
} jsrt_fetch_context_t;

/* ---- AbortSignal handle table -------------------------------------------
 * The 'abort' event listener used to carry the raw jsrt_fetch_context_t*
 * pointer in a JS Int64. If a JS caller kept a reference to the AbortSignal
 * (or its listener) beyond the fetch lifetime and fired 'abort' afterwards,
 * fetch_abort_handler would dereference a freed ctx -> heap corruption /
 * SIGSEGV (observed on Android Scudo as "Pointer tag ... was truncated").
 * Use an indirect integer handle instead: ctx is registered on creation and
 * unregistered on free, so a stale handle simply fails the lookup. */
#define FETCH_ABORT_HANDLE_INVALID 0
static jsrt_fetch_context_t* g_abort_handles[4096];  /* index = handle id */
static unsigned int g_abort_next_handle = 1;

static int fetch_abort_register(jsrt_fetch_context_t* ctx) {
  for (unsigned int tries = 0; tries < 4095; tries++) {
    unsigned int id = g_abort_next_handle++;
    if (g_abort_next_handle == FETCH_ABORT_HANDLE_INVALID)
      g_abort_next_handle = 1;
    if (id == FETCH_ABORT_HANDLE_INVALID || g_abort_handles[id] != NULL)
      continue;
    g_abort_handles[id] = ctx;
    ctx->abort_handle = (int)id;
    return (int)id;
  }
  return -1;
}

static void fetch_abort_unregister(jsrt_fetch_context_t* ctx) {
  if (ctx && ctx->abort_handle > 0 && ctx->abort_handle < 4096) {
    g_abort_handles[ctx->abort_handle] = NULL;
    ctx->abort_handle = 0;
  }
}

static jsrt_fetch_context_t* fetch_abort_lookup(int handle) {
  if (handle <= 0 || handle >= 4096)
    return NULL;
  return g_abort_handles[handle];
}

static int headers_copy_from_jsobject(JSContext* ctx, JSValue headers_map, JSValueConst source);

// Forward declarations for redirect support
static char* resolve_redirect_url(const char* location, const char* base_url);
static void fetch_start_internal(JSContext* ctx, const char* url, const char* method, const char* body,
                                 size_t body_len, jsrt_header_entry_t* headers, JSValue resolve_func,
                                 JSValue reject_func, int redirect_count, JSValueConst signal);
static int fetch_maybe_redirect(jsrt_fetch_context_t* ctx);

typedef enum {
  JSRT_HEADERS_ITERATOR_KEYS,
  JSRT_HEADERS_ITERATOR_VALUES,
  JSRT_HEADERS_ITERATOR_ENTRIES,
} jsrt_headers_iterator_kind_t;

static JSValue headers_create_iterator(JSContext* ctx, JSValueConst headers_map, jsrt_headers_iterator_kind_t kind);
static JSValue headers_entries(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue headers_keys(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue headers_values(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue headers_for_each(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue headers_symbol_iterator(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

static int parse_url(const char* url, char** host, int* port, char** path, int* is_https) {
  jsrt_url_t parsed;

  if (jsrt_url_parse(url, &parsed) != 0) {
    return -1;
  }

  // Copy parsed components
  *host = strdup(parsed.host);
  *port = parsed.port;
  *path = strdup(parsed.path);
  *is_https = parsed.is_secure ? 1 : 0;

  // Check for allocation failures
  if (!*host || !*path) {
    free(*host);
    free(*path);
    jsrt_url_free(&parsed);
    return -1;
  }

  jsrt_url_free(&parsed);
  return 0;
}

// Check if a host matches the no_proxy pattern list.
// no_proxy is a comma-separated list of hostnames/IPs. A leading dot means
// subdomain match (e.g., ".example.com" matches "foo.example.com").
static int host_in_no_proxy(const char* host, const char* no_proxy) {
  if (!no_proxy || !*no_proxy)
    return 0;

  char* dup = strdup(no_proxy);
  if (!dup)
    return 0;

  char* saveptr = NULL;
  char* token = strtok_r(dup, ",", &saveptr);
  while (token) {
    // Trim whitespace
    while (*token == ' ' || *token == '\t')
      token++;
    char* end = token + strlen(token) - 1;
    while (end > token && (*end == ' ' || *end == '\t'))
      *end-- = '\0';

    if (*token == '\0')
      goto next;

    if (token[0] == '.') {
      // Subdomain match: .example.com matches foo.example.com and example.com
      size_t tlen = strlen(token);
      size_t hlen = strlen(host);
      if (hlen >= tlen - 1) {
        if (strcasecmp(host + hlen - (tlen - 1), token + 1) == 0)
          { free(dup); return 1; }
        if (hlen >= tlen && strcasecmp(host + hlen - tlen, token) == 0)
          { free(dup); return 1; }
      }
    } else {
      if (strcasecmp(host, token) == 0)
        { free(dup); return 1; }
    }

  next:
    token = strtok_r(NULL, ",", &saveptr);
  }

  free(dup);
  return 0;
}

// Determine proxy for a given URL scheme and host.
// Returns malloc'd proxy URL string (caller must free) or NULL if no proxy.
static char* get_proxy_for_url(int is_https, const char* host) {
  const char* proxy_env = is_https ? "https_proxy" : "http_proxy";
  const char* proxy = getenv(proxy_env);
  if (!proxy || !*proxy) {
    proxy = getenv(is_https ? "HTTPS_PROXY" : "HTTP_PROXY");
  }
  if (!proxy || !*proxy)
    return NULL;

  // Check no_proxy
  const char* no_proxy = getenv("no_proxy");
  if (!no_proxy || !*no_proxy)
    no_proxy = getenv("NO_PROXY");
  if (host_in_no_proxy(host, no_proxy))
    return NULL;

  return strdup(proxy);
}

// Parse a proxy URL like "http://127.0.0.1:18080" into host and port.
static int parse_proxy_url(const char* proxy_url, char** host, int* port) {
  jsrt_url_t parsed;
  if (jsrt_url_parse(proxy_url, &parsed) != 0)
    return -1;

  *host = strdup(parsed.host);
  *port = parsed.port > 0 ? parsed.port : (parsed.is_secure ? 443 : 80);

  jsrt_url_free(&parsed);
  if (!*host)
    return -1;
  return 0;
}

static char* build_http_request(const char* method, const char* path, const char* host, int port, const char* body,
                                size_t body_len, jsrt_header_entry_t* headers) {
  // Use the shared HTTP request builder
  // Note: jsrt_header_entry_t and jsrt_http_header_entry_t are compatible types
  return jsrt_http_build_request(method, path, host, port, body, body_len, (jsrt_http_header_entry_t*)headers);
}

static void free_header_list(jsrt_header_entry_t* headers) {
  while (headers) {
    jsrt_header_entry_t* next = headers->next;
    free(headers->name);
    free(headers->value);
    free(headers);
    headers = next;
  }
}

// Remove all header entries whose name matches `name` (case-insensitive).
static void headers_remove_by_name(jsrt_header_entry_t** head, const char* name) {
  jsrt_header_entry_t** pp = head;
  while (*pp) {
    if (strcasecmp((*pp)->name, name) == 0) {
      jsrt_header_entry_t* victim = *pp;
      *pp = victim->next;
      free(victim->name);
      free(victim->value);
      free(victim);
    } else {
      pp = &(*pp)->next;
    }
  }
}

/* ---- Idempotent promise settle -------------------------------------------
 * The resolve/reject callbacks can be reached from multiple async paths:
 * the HTTP read callback, on_connect/on_resolve error paths, the HTTPS worker
 * completion callback, and the AbortSignal handler. Before this helper, each
 * path did JS_Call(fn) + JS_FreeValue(error) directly but did NOT clear the
 * callback, so a late 'abort' (signals are commonly kept/reused by callers)
 * could Call+Free the same JSValue again -> double-free of the JS function
 * object. On Android Scudo/MTE this manifests as
 * "Pointer tag ... was truncated" followed by SIGABRT (signal 6).
 *
 * These helpers guarantee settle happens at most once: the callback is moved
 * out and the slot cleared BEFORE invoking it, so any reentrant/late path sees
 * an empty slot and becomes a no-op. The error/response value ownership is
 * taken by the helper (it always frees it).
 */
static void fetch_settle_reject(jsrt_fetch_context_t* ctx, JSValue error) {
  JSContext* jctx = (ctx && ctx->rt) ? ctx->rt->ctx : NULL;
  if (ctx && !ctx->settled && jctx && !JS_IsUndefined(ctx->reject_func)) {
    ctx->settled = 1;
    JSValue fn = ctx->reject_func;
    ctx->reject_func = JS_UNDEFINED;   /* clear before Call (reentrancy-safe) */
    if (!JS_IsUndefined(ctx->resolve_func)) {
      JS_FreeValue(jctx, ctx->resolve_func);
      ctx->resolve_func = JS_UNDEFINED;
    }
    JSValue ret = JS_Call(jctx, fn, JS_UNDEFINED, 1, &error);
    if (JS_IsException(ret)) {
      JSValue exc = JS_GetException(jctx);  /* 消费回调异常，避免悬挂 */
      JS_FreeValue(jctx, exc);
    }
    JS_FreeValue(jctx, ret);  /* JS_Call 返回值必须释放，否则每次 settle 泄漏 */
    JS_FreeValue(jctx, fn);
  }
  if (jctx)
    JS_FreeValue(jctx, error);
}

/*
 * Build the standard rejection reason for an aborted fetch.
 *
 * WHATWG Fetch: when a request is aborted, fetch() rejects with the
 * AbortSignal's `reason`. If no reason was supplied, the signal's default
 * reason is a DOMException whose name is "AbortError".
 *
 * The old code created a plain Error with a hand-set `name="AbortError"`,
 * which is neither `instanceof DOMException` nor does it honour a custom
 * `controller.abort(reason)`. This helper fixes both: callers get the real
 * signal reason (so `err === controller.signal.reason` holds), and the default
 * is a genuine AbortError DOMException.
 *
 * Returns a newly referenced JSValue; ownership transfers to the caller,
 * which hands it to fetch_settle_reject (the helper frees it).
 */
static JSValue fetch_make_abort_error(JSContext* ctx, JSValueConst signal) {
  /* Prefer the signal's own reason (matches `signal.reason` / custom abort()). */
  if (!JS_IsUndefined(signal) && !JS_IsNull(signal) && JS_IsObject(signal)) {
    JSValue reason = JS_GetPropertyStr(ctx, signal, "reason");
    if (!JS_IsException(reason)) {
      if (!JS_IsUndefined(reason) && !JS_IsNull(reason)) {
        return reason;  /* transfer: caller owns this reference */
      }
      JS_FreeValue(ctx, reason);
    } else {
      JSValue exc = JS_GetException(ctx);
      JS_FreeValue(ctx, exc);
    }
  }

  /* Default: genuine AbortError DOMException. */
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue dom_ctor = JS_GetPropertyStr(ctx, global, "DOMException");
  JS_FreeValue(ctx, global);
  if (!JS_IsException(dom_ctor) && JS_IsObject(dom_ctor)) {
    JSValue args[2] = {JS_NewString(ctx, "The operation was aborted."),
                       JS_NewString(ctx, "AbortError")};
    JSValue dom_err = JS_CallConstructor(ctx, dom_ctor, 2, args);
    JS_FreeValue(ctx, args[0]);
    JS_FreeValue(ctx, args[1]);
    JS_FreeValue(ctx, dom_ctor);
    if (!JS_IsException(dom_err)) {
      return dom_err;
    }
    JSValue exc = JS_GetException(ctx);
    JS_FreeValue(ctx, exc);
  } else {
    JS_FreeValue(ctx, dom_ctor);
  }

  /* Last-resort fallback keeps the old shape if DOMException is unavailable. */
  JSValue error = JS_NewError(ctx);
  JS_SetPropertyStr(ctx, error, "name", JS_NewString(ctx, "AbortError"));
  JS_SetPropertyStr(ctx, error, "message", JS_NewString(ctx, "The operation was aborted."));
  return error;
}

/*
 * Build a WHATWG Fetch / Node.js-standard network error.
 *
 * Per the Fetch spec (and Node/undici), a network failure rejects fetch()
 * with a TypeError whose message is "fetch failed", and the low-level reason
 * is exposed through the `cause` property.
 *
 * drpy-node's fetchAxios.js classifies network failures with
 * `err.name === 'TypeError' && err.message.includes('fetch')`. A plain Error
 * fell through to the generic branch and surfaced as confusing downstream
 * errors (e.g. `cannot read property 'data' of undefined`). Keeping the
 * original message inside `cause` preserves full diagnostics.
 *
 * Returns a newly referenced JSValue; ownership transfers to the caller,
 * which hands it to fetch_settle_reject (the helper frees it).
 */
static JSValue fetch_make_network_error(JSContext* ctx, const char* detail, const char* code) {
  JSValue error = JS_NewTypeError(ctx, "fetch failed");
  JSValue cause = JS_NewError(ctx);
  JS_SetPropertyStr(ctx, cause, "message", JS_NewString(ctx, detail ? detail : "network error"));
  if (code) {
    JS_SetPropertyStr(ctx, cause, "code", JS_NewString(ctx, code));
  }
  JS_SetPropertyStr(ctx, error, "cause", cause);
  return error;
}

static void fetch_settle_resolve(jsrt_fetch_context_t* ctx, JSValue value) {
  JSContext* jctx = (ctx && ctx->rt) ? ctx->rt->ctx : NULL;
  if (ctx && !ctx->settled && jctx && !JS_IsUndefined(ctx->resolve_func)) {
    ctx->settled = 1;
    JSValue fn = ctx->resolve_func;
    ctx->resolve_func = JS_UNDEFINED;  /* clear before Call (reentrancy-safe) */
    if (!JS_IsUndefined(ctx->reject_func)) {
      JS_FreeValue(jctx, ctx->reject_func);
      ctx->reject_func = JS_UNDEFINED;
    }
    JSValue ret = JS_Call(jctx, fn, JS_UNDEFINED, 1, &value);
    if (JS_IsException(ret)) {
      JSValue exc = JS_GetException(jctx);
      JS_FreeValue(jctx, exc);
    }
    JS_FreeValue(jctx, ret);  /* JS_Call 返回值必须释放 */
    JS_FreeValue(jctx, fn);
  }
  if (jctx)
    JS_FreeValue(jctx, value);
}

static void fetch_context_free(jsrt_fetch_context_t* ctx) {
  if (!ctx || ctx->freed)
    return;

  /* UAF fix: if a uv_getaddrinfo request is still in flight, libuv keeps a
   * pointer to (ctx->dns_req) whose ->data points back to ctx. Freeing ctx now
   * leaves that callback holding a dangling pointer; when DNS completes,
   * on_resolve() dereferences freed memory (JS_NewError on ctx->rt->ctx) and
   * crashes. Defer the actual free to on_resolve() instead. */
  if (ctx->dns_pending) {
    ctx->free_after_dns = 1;
    return;
  }

  ctx->freed = 1;  // Prevent double-free if JS_Call reenters

  /* Unregister the abort handle BEFORE the ctx memory goes away, so any
   * later (stale) 'abort' event resolves to NULL instead of freed memory. */
  fetch_abort_unregister(ctx);

  // Clean up SSL resources
  if (ctx->ssl_client) {
    jsrt_ssl_client_free(ctx->ssl_client);
    ctx->ssl_client = NULL;
  }

  free(ctx->host);
  free(ctx->path);
  free(ctx->method);
  free(ctx->body);
  free(ctx->request_buffer);
  free(ctx->response_buffer);
  free(ctx->connect_host);
  free(ctx->url);

  if (ctx->headers) {
    free_header_list(ctx->headers);
  }

  if (ctx->parser) {
    jsrt_http_parser_destroy(ctx->parser);
  }

  if (ctx->rt && ctx->rt->ctx) {
    JSContext* jctx = ctx->rt->ctx;
    // Remove the abort event listener from the signal (if it was added) so
    // the signal does not keep a reference to the now-freed fetch context.
    if (ctx->abort_listener_added && !JS_IsUndefined(ctx->abort_signal) &&
        !JS_IsNull(ctx->abort_signal)) {
      JSValue remove_fn = JS_GetPropertyStr(jctx, ctx->abort_signal, "removeEventListener");
      if (JS_IsFunction(jctx, remove_fn)) {
        JSValue args[2] = {JS_NewString(jctx, "abort"), ctx->abort_handler};
        JS_Call(jctx, remove_fn, ctx->abort_signal, 2, args);
        JS_FreeValue(jctx, args[0]);
      }
      JS_FreeValue(jctx, remove_fn);
    }
    if (!JS_IsUndefined(ctx->abort_signal)) {
      JS_FreeValue(jctx, ctx->abort_signal);
    }
    if (!JS_IsUndefined(ctx->abort_handler)) {
      JS_FreeValue(jctx, ctx->abort_handler);
    }
    if (!JS_IsUndefined(ctx->resolve_func)) {
      JS_FreeValue(jctx, ctx->resolve_func);
    }
    if (!JS_IsUndefined(ctx->reject_func)) {
      JS_FreeValue(jctx, ctx->reject_func);
    }
  }

  free(ctx);
}

static void on_close(uv_handle_t* handle) {
  jsrt_fetch_context_t* ctx = (jsrt_fetch_context_t*)handle->data;
  if (ctx) {
    /* Do NOT clear ctx->closing here - it prevents reentrant
     * fetch_context_safe_close calls during JS_Call in fetch_context_free
     * from triggering another uv_close on the already-closed handle. */
    fetch_context_free(ctx);
  }
}

/**
 * Safely close a fetch context, avoiding use-after-free.
 *
 * When the libuv tcp_handle has been initialized (uv_tcp_init was called),
 * we MUST NOT call fetch_context_free directly because libuv still holds a
 * reference to the handle and will access ctx->tcp_handle during
 * uv__stream_destroy. Instead, we call uv_close which schedules the handle
 * for closure; the on_close callback then calls fetch_context_free.
 *
 * If the handle has NOT been initialized yet (early error path before
 * uv_tcp_init), we can free directly.
 *
 * Key fixes:
 * - tcp_initialized flag: prevents calling uv_is_closing/uv_close on
 *   uninitialized handle (C-1 fix)
 * - closing flag NOT cleared in on_close: prevents reentrant double-close
 *   during JS_Call in fetch_context_free (C-2 fix)
 * - All bare uv_close calls replaced with this function (C-4 fix)
 */
static void fetch_context_safe_close(jsrt_fetch_context_t* ctx) {
  if (!ctx || ctx->freed)
    return;

  /* Already closing/closed - on_close will handle cleanup */
  if (ctx->closing)
    return;

  /* If HTTPS work is in progress (uv_queue_work dispatched but done_cb not
   * yet called), we must NOT close the tcp_handle or free ctx — the worker
   * thread (https_work_cb) may still be using the fd and ctx. Instead, set
   * the aborted flag so https_work_cb exits ASAP, and let https_done_cb
   * call fetch_context_safe_close when the work completes. */
  if (ctx->work_started) {
    __atomic_store_n(&ctx->aborted, 1, __ATOMIC_RELEASE);
    /* Try to cancel the work request. If work_cb hasn't started yet, this
     * will succeed and done_cb will be called with UV_ECANCELED. If work_cb
     * is already running, uv_cancel returns UV_EBUSY and we just wait for
     * the 3s timeout + abort check to end it. */
    uv_cancel((uv_req_t*)&ctx->work_req);
    return;  /* https_done_cb will handle cleanup */
  }

  /* Only use uv_close if tcp_handle was actually initialized via uv_tcp_init.
   * Calling uv_is_closing or uv_close on an uninitialized handle is UB. */
  if (ctx->tcp_initialized && ctx->rt && ctx->rt->uv_loop) {
    if (!uv_is_closing((uv_handle_t*)&ctx->tcp_handle)) {
      /* Handle is initialized and not closing - close via uv_close.
       * on_close callback will call fetch_context_free. */
      ctx->closing = 1;
      uv_close((uv_handle_t*)&ctx->tcp_handle, on_close);
      return;
    }
    /* Handle is already closing - on_close will free ctx, nothing to do */
    return;
  }

  /* tcp_handle not initialized (early error path) - safe to free directly */
  fetch_context_free(ctx);
}

// Resolve a (possibly relative) redirect Location against the base request URL.
// Returns a malloc'd absolute URL string (caller must free), or NULL on failure.
static char* resolve_redirect_url(const char* location, const char* base_url) {
  if (!location || !base_url)
    return NULL;

  // Absolute URL: http://... or https://...
  if (strncasecmp(location, "http://", 7) == 0 || strncasecmp(location, "https://", 8) == 0) {
    return strdup(location);
  }

  // Protocol-relative URL: //host/path
  if (location[0] == '/' && location[1] == '/') {
    const char* proto_end = strstr(base_url, "://");
    if (proto_end) {
      size_t proto_len = proto_end - base_url;
      size_t loc_len = strlen(location);
      char* result = malloc(proto_len + 1 + loc_len + 1);
      if (result) {
        memcpy(result, base_url, proto_len);
        result[proto_len] = ':';
        memcpy(result + proto_len + 1, location, loc_len + 1);
      }
      return result;
    }
    return strdup(location);
  }

  // Absolute path: /path
  if (location[0] == '/') {
    const char* proto_end = strstr(base_url, "://");
    if (proto_end) {
      const char* host_start = proto_end + 3;
      const char* path_start = strchr(host_start, '/');
      size_t host_len = path_start ? (size_t)(path_start - base_url) : strlen(base_url);
      size_t loc_len = strlen(location);
      char* result = malloc(host_len + loc_len + 1);
      if (result) {
        memcpy(result, base_url, host_len);
        memcpy(result + host_len, location, loc_len + 1);
      }
      return result;
    }
    return strdup(location);
  }

  // Relative path: resolve against the directory of the base URL path
  const char* proto_end = strstr(base_url, "://");
  if (proto_end) {
    const char* host_start = proto_end + 3;
    const char* path_start = strchr(host_start, '/');
    if (path_start) {
      const char* last_slash = strrchr(path_start, '/');
      if (last_slash) {
        size_t base_len = last_slash - base_url + 1;
        size_t loc_len = strlen(location);
        char* result = malloc(base_len + loc_len + 1);
        if (result) {
          memcpy(result, base_url, base_len);
          memcpy(result + base_len, location, loc_len + 1);
        }
        return result;
      }
    }
  }

  return strdup(location);
}

// Build a Response JS object from the parsed HTTP message, setting the
// WHATWG `url` and `redirected` properties from the fetch context.
static JSValue jsrt_build_response(jsrt_fetch_context_t* ctx) {
  JSValue response_obj = jsrt_http_message_to_js(ctx->rt->ctx, ctx->parser->current_message);
  if (JS_IsException(response_obj))
    return response_obj;
  if (ctx->url) {
    JS_SetPropertyStr(ctx->rt->ctx, response_obj, "url", JS_NewString(ctx->rt->ctx, ctx->url));
  }
  JS_SetPropertyStr(ctx->rt->ctx, response_obj, "redirected",
                    JS_NewBool(ctx->rt->ctx, ctx->redirect_count > 0));
  return response_obj;
}

static void on_read(uv_stream_t* stream, ssize_t nread, const uv_buf_t* buf) {
  jsrt_fetch_context_t* ctx = (jsrt_fetch_context_t*)stream->data;

  if (!ctx || !ctx->rt || !ctx->rt->ctx) {
    if (buf->base)
      free(buf->base);
    return;
  }

  if (nread < 0) {
    if (nread == UV_EOF) {
      // Force complete parsing on EOF
      if (ctx->parser && ctx->parser->current_message) {
        // Try to finish parsing with empty data to trigger completion
        jsrt_http_parser_execute(ctx->parser, "", 0);

        if (ctx->parser->current_message->status_code > 0) {
          // We have a valid response, mark as complete if not already
          if (!ctx->parser->current_message->complete) {
            ctx->parser->current_message->complete = 1;
          }
          // Check for 3xx redirect before resolving the promise
          if (fetch_maybe_redirect(ctx)) {
            // Redirect followed: promise/resources transferred to a new fetch.
            // Just close this connection; do not resolve here.
          } else {
            JSValue response_obj = jsrt_build_response(ctx);
            fetch_settle_resolve(ctx, response_obj);
          }
        } else {
          JSValue error = fetch_make_network_error(ctx->rt->ctx, "Incomplete HTTP response", "ECONNRESET");
          fetch_settle_reject(ctx, error);
        }
      } else {
        JSValue error = fetch_make_network_error(ctx->rt->ctx, "No HTTP response received", "ECONNRESET");
        fetch_settle_reject(ctx, error);
      }
    } else {
      char error_msg[256];
      snprintf(error_msg, sizeof(error_msg), "Read error: %s", uv_strerror(nread));
      JSValue error = fetch_make_network_error(ctx->rt->ctx, error_msg, uv_err_name(nread));
      fetch_settle_reject(ctx, error);
    }

    fetch_context_safe_close(ctx);
    if (buf->base)
      free(buf->base);
    return;
  }

  if (nread > 0) {
    jsrt_http_error_t result = jsrt_http_parser_execute(ctx->parser, buf->base, nread);

    if (result != JSRT_HTTP_OK && result != JSRT_HTTP_ERROR_INCOMPLETE) {
      JSValue error = fetch_make_network_error(ctx->rt->ctx, "HTTP parsing error", "ECONNRESET");
      fetch_settle_reject(ctx, error);
      fetch_context_safe_close(ctx);
    } else if (ctx->parser->current_message && ctx->parser->current_message->complete) {
      // Check for 3xx redirect before resolving the promise
      if (fetch_maybe_redirect(ctx)) {
        // Redirect followed: promise/resources transferred to a new fetch.
        fetch_context_safe_close(ctx);
      } else {
        JSValue response_obj = jsrt_build_response(ctx);
        fetch_settle_resolve(ctx, response_obj);
        fetch_context_safe_close(ctx);
      }
    }
  }

  if (buf->base)
    free(buf->base);
}

static void alloc_buffer(uv_handle_t* handle, size_t suggested_size, uv_buf_t* buf) {
  buf->base = malloc(suggested_size);
  buf->len = suggested_size;
}

static void on_write(uv_write_t* req, int status) {
  if (status != 0) {
    jsrt_fetch_context_t* ctx = (jsrt_fetch_context_t*)req->handle->data;
    if (ctx && ctx->rt && ctx->rt->ctx) {
      char error_msg[256];
      snprintf(error_msg, sizeof(error_msg), "Write failed: %s", uv_strerror(status));
      JSValue error = fetch_make_network_error(ctx->rt->ctx, error_msg, uv_err_name(status));
      fetch_settle_reject(ctx, error);
      fetch_context_safe_close(ctx);
    }
  }
}

// ============================================================================
// HTTPS worker-thread implementation
//
// The entire SSL handshake + HTTP request write + response read cycle is
// executed in a libuv worker thread (via uv_queue_work) so that the main
// event loop is not blocked. This is critical for concurrent fetch support:
// the previous synchronous implementation stalled the event loop for up to
// 9 seconds per HTTPS request (handshake + write + read, each with 3s
// timeout), causing all other concurrent fetches, DNS callbacks, and abort
// signals to be queued until the stall ended.
//
// Thread-safety contract:
//   - https_work_cb runs in the libuv thread pool. It MUST NOT touch any
//     QuickJS API (JSContext, JSValue, JS_Call, JS_NewString, etc.).
//     It only operates on C data structures: the SSL client, the socket fd,
//     the HTTP parser, and C-string buffers.
//   - https_done_cb runs on the main thread after work_cb completes. It
//     handles all JS operations (resolve/reject promise, build response).
//   - ctx->aborted is declared volatile int and is safe to read from the
//     worker thread (set by the main thread via AbortController).
// ============================================================================

static void https_work_cb(uv_work_t* req) {
  jsrt_fetch_context_t* ctx = (jsrt_fetch_context_t*)req->data;
  if (!ctx || !ctx->ssl_client) {
    ctx->work_result = -1;
    return;
  }

  int fd;
  int ret_fd = uv_fileno((uv_handle_t*)&ctx->tcp_handle, (uv_os_fd_t*)&fd);
  if (ret_fd != 0) {
    ctx->work_result = -1;
    return;
  }

  // Set socket to blocking mode with timeout for each SSL operation.
  // 3s for handshake/send, 8s for receive (reduced from 5s/10s to free
  // worker threads faster under high concurrency, preventing thread pool
  // exhaustion during aggregate search with many sources).
  int flags = fcntl(fd, F_GETFL, 0);
  ctx->saved_fd_flags = flags;
  if (flags >= 0) {
    fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
  }
#ifdef _WIN32
  /* Winsock expects DWORD milliseconds for SO_*TIMEO, not struct timeval. */
  DWORD snd_ms = 3000, rcv_ms = 8000;
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char*)&snd_ms, sizeof(snd_ms));
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rcv_ms, sizeof(rcv_ms));
#else
  struct timeval tv;
  tv.tv_sec = 3;
  tv.tv_usec = 0;
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  tv.tv_sec = 8;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif

  // If using proxy, send CONNECT request to establish tunnel
  if (ctx->use_proxy) {
    char connect_req[1024];
    snprintf(connect_req, sizeof(connect_req),
             "CONNECT %s:%d HTTP/1.1\r\nHost: %s:%d\r\nProxy-Connection: keep-alive\r\n\r\n",
             ctx->host, ctx->port, ctx->host, ctx->port);
    int connect_len = strlen(connect_req);
    int sent = 0;
    while (sent < connect_len) {
      int n = send(fd, connect_req + sent, connect_len - sent, 0);
      if (n <= 0) {
        ctx->work_result = -1;
        return;
      }
      sent += n;
    }
    // Read CONNECT response
    char connect_resp[4096];
    int resp_len = 0;
    while (resp_len < (int)sizeof(connect_resp) - 1) {
      int n = recv(fd, connect_resp + resp_len, sizeof(connect_resp) - 1 - resp_len, 0);
      if (n <= 0) break;
      resp_len += n;
      connect_resp[resp_len] = '\0';
      if (strstr(connect_resp, "\r\n\r\n")) break;
    }
    if (resp_len < 12 || strncmp(connect_resp + 9, "200", 3) != 0) {
      ctx->work_result = -1;
      return;
    }
  }

  // Check abort before handshake
  if (__atomic_load_n(&ctx->aborted, __ATOMIC_ACQUIRE)) {
    ctx->work_result = -1;
    return;
  }

  // SSL handshake (blocking, with timeout) — runs in worker thread, does not
  // touch any JS API. jsrt_ssl_client_handshake only calls BoringSSL functions.
  int handshake_ret = jsrt_ssl_client_handshake(ctx->ssl_client);
  if (handshake_ret != 1) {
    ctx->work_result = -1;
    return;
  }

  // Check abort after handshake
  if (__atomic_load_n(&ctx->aborted, __ATOMIC_ACQUIRE)) {
    ctx->work_result = -1;
    return;
  }

  // Write request via SSL
  int written = jsrt_ssl_client_write(ctx->ssl_client, ctx->request_buffer, ctx->request_len);
  if (written <= 0) {
    ctx->work_result = -1;
    return;
  }

  // Read response via SSL (loop until complete or timeout)
  char read_buf[16384];
  int read_total = 0;
  int parse_ok = 1;

  while (1) {
    if (__atomic_load_n(&ctx->aborted, __ATOMIC_ACQUIRE)) {
      parse_ok = 0;
      break;
    }
    int n = jsrt_ssl_client_read(ctx->ssl_client, read_buf, sizeof(read_buf));
    if (n > 0) {
      // http_parser_execute only operates on C structures (no JS API)
      jsrt_http_error_t result = jsrt_http_parser_execute(ctx->parser, read_buf, n);
      if (result != JSRT_HTTP_OK && result != JSRT_HTTP_ERROR_INCOMPLETE) {
        parse_ok = 0;
        break;
      }
      if (ctx->parser->current_message && ctx->parser->current_message->complete) {
        break;
      }
      read_total += n;
    } else if (n == 0) {
      /* EOF: peer closed the connection. Only a complete response may be
       * treated as success; otherwise this is a truncated body (e.g. a cut
       * m3u8 playlist) that must never be resolved as valid. */
      if (!ctx->parser->current_message || !ctx->parser->current_message->complete) {
        parse_ok = 0;
      }
      break;
    } else {
      /* n < 0: SSL read error or timeout. Never resolve a failed read as a
       * successful (possibly truncated) response — this is the exact path
       * that produced "SSL read failed or timeout" on flaky networks. */
      parse_ok = 0;
      break;
    }
  }

  // Force complete parsing
  if (parse_ok && ctx->parser && ctx->parser->current_message) {
    jsrt_http_parser_execute(ctx->parser, "", 0);
  }

  ctx->work_read_total = read_total;
  ctx->work_result = parse_ok ? 0 : -1;
}

static void https_done_cb(uv_work_t* req, int status) {
  jsrt_fetch_context_t* ctx = (jsrt_fetch_context_t*)req->data;
  if (!ctx || !ctx->rt || !ctx->rt->ctx) {
    if (ctx) {
      ctx->work_started = 0;
      fetch_context_safe_close(ctx);
    }
    return;
  }

  /* Mark work as complete so fetch_context_safe_close will proceed with
   * uv_close instead of deferring to this callback. */
  ctx->work_started = 0;

  // Restore non-blocking mode and clear timeout
  int fd;
  if (uv_fileno((uv_handle_t*)&ctx->tcp_handle, (uv_os_fd_t*)&fd) == 0) {
    if (ctx->saved_fd_flags >= 0) {
      fcntl(fd, F_SETFL, ctx->saved_fd_flags | O_NONBLOCK);
    }
#ifdef _WIN32
    /* Winsock takes a DWORD of milliseconds, not struct timeval. */
    DWORD tv_ms = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv_ms, sizeof(tv_ms));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv_ms, sizeof(tv_ms));
#else
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
  }

  // If uv_queue_work was cancelled or the fetch was aborted, reject with the
  // standard abort reason (signal.reason, default AbortError DOMException).
  if (status == UV_ECANCELED || __atomic_load_n(&ctx->aborted, __ATOMIC_ACQUIRE)) {
    JSValue error = fetch_make_abort_error(ctx->rt->ctx, ctx->abort_signal);
    fetch_settle_reject(ctx, error);
    fetch_context_safe_close(ctx);
    return;
  }

  // Resolve or reject based on work_result
  if (ctx->work_result == 0 && ctx->parser && ctx->parser->current_message &&
      ctx->parser->current_message->status_code > 0) {
    if (!ctx->parser->current_message->complete) {
      ctx->parser->current_message->complete = 1;
    }
    // Check for 3xx redirect before resolving the promise
    if (fetch_maybe_redirect(ctx)) {
      // Redirect followed: promise/resources transferred to a new fetch.
    } else {
      JSValue response_obj = jsrt_build_response(ctx);
      fetch_settle_resolve(ctx, response_obj);
    }
  } else {
    JSValue error = fetch_make_network_error(
        ctx->rt->ctx,
        ctx->work_read_total > 0 ? "SSL HTTP parsing error" : "SSL read failed or timeout", ctx->work_read_total > 0 ? "ECONNRESET" : "ETIMEDOUT");
    fetch_settle_reject(ctx, error);
  }

  fetch_context_safe_close(ctx);
}

static void on_connect(uv_connect_t* req, int status) {
  jsrt_fetch_context_t* ctx = (jsrt_fetch_context_t*)req->data;

  if (!ctx || !ctx->rt || !ctx->rt->ctx) {
    if (ctx)
      fetch_context_safe_close(ctx);
    return;
  }

  if (status != 0) {
    char error_msg[256];
    snprintf(error_msg, sizeof(error_msg), "Connection failed: %s", uv_strerror(status));
    JSValue error = fetch_make_network_error(ctx->rt->ctx, error_msg, uv_err_name(status));
    fetch_settle_reject(ctx, error);
    fetch_context_safe_close(ctx);
    return;
  }

  // Handle SSL/TLS for HTTPS connections — offloaded to worker thread
  if (ctx->is_https) {
    // Initialize SSL global functions (loads BoringSSL dynamically).
    // Done on the main thread because dlopen may not be thread-safe.
    if (!jsrt_ssl_global_init()) {
      JSValue error = fetch_make_network_error(ctx->rt->ctx, "SSL/TLS functions not available", NULL);
      fetch_settle_reject(ctx, error);
      fetch_context_safe_close(ctx);
      return;
    }

    // Create SSL client on the main thread (SSL_CTX is shared & mutex-guarded)
    ctx->ssl_client = jsrt_ssl_client_new();
    if (!ctx->ssl_client) {
      JSValue error = fetch_make_network_error(ctx->rt->ctx, "Failed to create SSL client", NULL);
      fetch_settle_reject(ctx, error);
      fetch_context_safe_close(ctx);
      return;
    }

    // Get fd and setup SSL client (SSL_set_fd + SNI)
    int fd;
    int ret_fd = uv_fileno((uv_handle_t*)&ctx->tcp_handle, (uv_os_fd_t*)&fd);
    if (ret_fd != 0) {
      JSValue error = fetch_make_network_error(ctx->rt->ctx, "Failed to get socket descriptor", NULL);
      fetch_settle_reject(ctx, error);
      fetch_context_safe_close(ctx);
      return;
    }
    if (jsrt_ssl_client_setup(ctx->ssl_client, fd, ctx->host) != 0) {
      JSValue error = fetch_make_network_error(ctx->rt->ctx, "Failed to setup SSL client", NULL);
      fetch_settle_reject(ctx, error);
      fetch_context_safe_close(ctx);
      return;
    }

    // Build HTTP request on the main thread (build_http_request is C-only)
    ctx->request_buffer =
        build_http_request(ctx->method, ctx->path, ctx->host, ctx->port, ctx->body, ctx->body_len, ctx->headers);
    if (!ctx->request_buffer) {
      JSValue error = fetch_make_network_error(ctx->rt->ctx, "Failed to build HTTP request", NULL);
      fetch_settle_reject(ctx, error);
      fetch_context_safe_close(ctx);
      return;
    }
    ctx->request_len = strlen(ctx->request_buffer);

    // Offload the entire SSL handshake + write + read cycle to a libuv
    // worker thread. This prevents the event loop from being blocked during
    // concurrent HTTPS fetches. The worker thread (https_work_cb) only
    // touches C data structures; all JS operations happen in https_done_cb
    // on the main thread after the work completes.
    ctx->work_req.data = ctx;
    ctx->work_started = 1;
    int qr = uv_queue_work(ctx->rt->uv_loop, &ctx->work_req, https_work_cb, https_done_cb);
    if (qr != 0) {
      JSValue error = fetch_make_network_error(ctx->rt->ctx, "Failed to queue HTTPS work", NULL);
      fetch_settle_reject(ctx, error);
      fetch_context_safe_close(ctx);
    }
    // https_done_cb will handle resolve/reject + safe_close
    return;
  }

  // For HTTP (non-SSL): use libuv event loop I/O
  // Restore non-blocking mode
  int ret = uv_read_start((uv_stream_t*)&ctx->tcp_handle, alloc_buffer, on_read);
  if (ret != 0) {
    char error_msg[256];
    snprintf(error_msg, sizeof(error_msg), "Read start failed: %s", uv_strerror(ret));
    JSValue error = fetch_make_network_error(ctx->rt->ctx, error_msg, uv_err_name(ret));
    fetch_settle_reject(ctx, error);
    fetch_context_safe_close(ctx);
    return;
  }

  ctx->request_buffer =
      build_http_request(ctx->method, ctx->path, ctx->host, ctx->port, ctx->body, ctx->body_len, ctx->headers);
  if (!ctx->request_buffer) {
    JSValue error = fetch_make_network_error(ctx->rt->ctx, "Failed to build HTTP request", NULL);
    fetch_settle_reject(ctx, error);
    fetch_context_safe_close(ctx);
    return;
  }

  ctx->request_len = strlen(ctx->request_buffer);
  uv_buf_t write_buf = uv_buf_init(ctx->request_buffer, ctx->request_len);

  ret = uv_write(&ctx->write_req, (uv_stream_t*)&ctx->tcp_handle, &write_buf, 1, on_write);
  if (ret != 0) {
    char error_msg[256];
    snprintf(error_msg, sizeof(error_msg), "Write failed: %s", uv_strerror(ret));
    JSValue error = fetch_make_network_error(ctx->rt->ctx, error_msg, uv_err_name(ret));
    fetch_settle_reject(ctx, error);
    fetch_context_safe_close(ctx);
  }
}

static void on_resolve(uv_getaddrinfo_t* req, int status, struct addrinfo* res) {
  jsrt_fetch_context_t* ctx = (jsrt_fetch_context_t*)req->data;

  /* UAF fix: DNS request has completed, so it is now safe to free ctx.
   * If fetch_context_free() was called while DNS was in flight it deferred
   * the free via free_after_dns; perform it here before any JS API use. */
  if (ctx) {
    ctx->dns_pending = 0;
    if (ctx->free_after_dns) {
      if (res)
        uv_freeaddrinfo(res);
      fetch_context_free(ctx);  /* now dns_pending==0 -> real free */
      return;
    }
  }

  if (!ctx || !ctx->rt || !ctx->rt->ctx) {
    if (ctx)
      fetch_context_safe_close(ctx);
    if (res)
      uv_freeaddrinfo(res);
    return;
  }

  if (status != 0) {
    /* getaddrinfo failed (Android bionic static: netd client unavailable).
     * Fall back to the DNS wire-protocol resolver before giving up. */
    struct addrinfo* fb = jsrt_dns_build_addrs(ctx->connect_host, AF_INET, 0);
    if (fb) {
      ctx->dns_req.data = ctx;
      res = fb;
      status = 0;  /* continue down the success path with fallback results */
    } else {
      char error_msg[256];
      snprintf(error_msg, sizeof(error_msg), "DNS resolution failed: %s", uv_strerror(status));
      JSValue error = fetch_make_network_error(ctx->rt->ctx, error_msg, "ENOTFOUND");
      fetch_settle_reject(ctx, error);
      fetch_context_safe_close(ctx);
      if (res)
        uv_freeaddrinfo(res);
      return;
    }
  }

  int ret = uv_tcp_init(ctx->rt->uv_loop, &ctx->tcp_handle);
  if (ret != 0) {
    char error_msg[256];
    snprintf(error_msg, sizeof(error_msg), "TCP initialization failed: %s", uv_strerror(ret));
    JSValue error = fetch_make_network_error(ctx->rt->ctx, error_msg, uv_err_name(ret));
    fetch_settle_reject(ctx, error);
    fetch_context_safe_close(ctx);
    if (res)
      uv_freeaddrinfo(res);
    return;
  }
  ctx->tcp_initialized = 1;  // Mark handle as initialized for safe_close

  ctx->tcp_handle.data = ctx;
  ctx->connect_req.data = ctx;

  /* The DNS fallback chain (jsrt_dns_build_addrs) parses addresses with
   * service=NULL, so ai_addr carries port 0; getaddrinfo results may also
   * arrive without a port when the caller passes a NULL service. Always
   * stamp the real port before connecting. */
  /* Store in the runtime cache for subsequent fetches to this host. */
  {
    JSRT_DnsCache* dns_cache = jsrt_dns_cache_for_runtime(ctx->rt);
    if (dns_cache) {
      jsrt_dns_cache_store(dns_cache, ctx->connect_host, res);
    }
  }
  if (res->ai_family == AF_INET) {
    ((struct sockaddr_in*)res->ai_addr)->sin_port = htons(ctx->connect_port);
  } else if (res->ai_family == AF_INET6) {
    ((struct sockaddr_in6*)res->ai_addr)->sin6_port = htons(ctx->connect_port);
  }

  ret = uv_tcp_connect(&ctx->connect_req, &ctx->tcp_handle, (const struct sockaddr*)res->ai_addr, on_connect);
  if (ret != 0) {
    char error_msg[256];
    snprintf(error_msg, sizeof(error_msg), "TCP connect failed: %s", uv_strerror(ret));
    JSValue error = fetch_make_network_error(ctx->rt->ctx, error_msg, uv_err_name(ret));
    fetch_settle_reject(ctx, error);
    fetch_context_safe_close(ctx);
  }

  if (res)
    uv_freeaddrinfo(res);
}

// Headers class implementation
static JSValue headers_get(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_UNDEFINED;
  }

  const char* name = JS_ToCString(ctx, argv[0]);
  if (!name) {
    return JS_UNDEFINED;
  }

  // Convert name to lowercase for case-insensitive lookup
  size_t name_len = strlen(name);
  char* lower_name = malloc(name_len + 1);
  for (size_t i = 0; i < name_len; i++) {
    lower_name[i] = (char)tolower((unsigned char)name[i]);
  }
  lower_name[name_len] = '\0';

  JSValue headers_map = JS_GetPropertyStr(ctx, this_val, "_headers");
  JSValue result = JS_GetPropertyStr(ctx, headers_map, lower_name);

  JS_FreeValue(ctx, headers_map);
  JS_FreeCString(ctx, name);
  free(lower_name);

  return JS_IsUndefined(result) ? JS_NULL : result;
}

static JSValue headers_set(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_UNDEFINED;
  }

  const char* name = JS_ToCString(ctx, argv[0]);
  if (!name) {
    return JS_UNDEFINED;
  }

  // Convert name to lowercase for case-insensitive storage
  size_t name_len = strlen(name);
  char* lower_name = malloc(name_len + 1);
  for (size_t i = 0; i < name_len; i++) {
    lower_name[i] = (char)tolower((unsigned char)name[i]);
  }
  lower_name[name_len] = '\0';

  JSValue headers_map = JS_GetPropertyStr(ctx, this_val, "_headers");
  JSValue value_str = JS_ToString(ctx, argv[1]);
  if (JS_IsException(value_str)) {
    JS_FreeValue(ctx, headers_map);
    JS_FreeCString(ctx, name);
    free(lower_name);
    return value_str;
  }

  JS_DefinePropertyValueStr(ctx, headers_map, lower_name, value_str, JS_PROP_C_W_E);

  JS_FreeValue(ctx, headers_map);
  JS_FreeCString(ctx, name);
  free(lower_name);

  return JS_UNDEFINED;
}

// Headers.append(name, value)
// If the header already exists, the new value is appended to the existing
// value, separated by ", " (RFC 7230). Otherwise it behaves like set().
static JSValue headers_append(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_UNDEFINED;
  }

  const char* name = JS_ToCString(ctx, argv[0]);
  if (!name) {
    return JS_UNDEFINED;
  }

  // Convert name to lowercase for case-insensitive storage
  size_t name_len = strlen(name);
  char* lower_name = malloc(name_len + 1);
  if (!lower_name) {
    JS_FreeCString(ctx, name);
    return JS_UNDEFINED;
  }
  for (size_t i = 0; i < name_len; i++) {
    lower_name[i] = (char)tolower((unsigned char)name[i]);
  }
  lower_name[name_len] = '\0';

  JSValue value_str = JS_ToString(ctx, argv[1]);
  if (JS_IsException(value_str)) {
    free(lower_name);
    JS_FreeCString(ctx, name);
    return value_str;
  }

  JSValue headers_map = JS_GetPropertyStr(ctx, this_val, "_headers");
  JSValue existing = JS_GetPropertyStr(ctx, headers_map, lower_name);

  if (JS_IsString(existing)) {
    // Append with ", " separator (RFC 7230)
    const char* old_val = JS_ToCString(ctx, existing);
    const char* new_val = JS_ToCString(ctx, value_str);
    if (old_val && new_val) {
      size_t new_len = strlen(old_val) + 2 + strlen(new_val) + 1;
      char* combined = malloc(new_len);
      if (combined) {
        snprintf(combined, new_len, "%s, %s", old_val, new_val);
        JS_DefinePropertyValueStr(ctx, headers_map, lower_name, JS_NewString(ctx, combined), JS_PROP_C_W_E);
        free(combined);
      }
    }
    if (old_val)
      JS_FreeCString(ctx, old_val);
    if (new_val)
      JS_FreeCString(ctx, new_val);
  } else {
    // New header, just set it
    JS_DefinePropertyValueStr(ctx, headers_map, lower_name, JS_DupValue(ctx, value_str), JS_PROP_C_W_E);
  }

  JS_FreeValue(ctx, existing);
  JS_FreeValue(ctx, headers_map);
  JS_FreeValue(ctx, value_str);
  free(lower_name);
  JS_FreeCString(ctx, name);

  return JS_UNDEFINED;
}

static JSValue headers_has(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }

  const char* name = JS_ToCString(ctx, argv[0]);
  if (!name) {
    return JS_FALSE;
  }

  // Convert name to lowercase for case-insensitive lookup
  size_t name_len = strlen(name);
  char* lower_name = malloc(name_len + 1);
  for (size_t i = 0; i < name_len; i++) {
    lower_name[i] = (char)tolower((unsigned char)name[i]);
  }
  lower_name[name_len] = '\0';

  JSValue headers_map = JS_GetPropertyStr(ctx, this_val, "_headers");
  JSValue value = JS_GetPropertyStr(ctx, headers_map, lower_name);
  JSValue result = JS_NewBool(ctx, !JS_IsUndefined(value));

  JS_FreeValue(ctx, headers_map);
  JS_FreeValue(ctx, value);
  JS_FreeCString(ctx, name);
  free(lower_name);

  return result;
}

static JSValue headers_delete(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_UNDEFINED;
  }

  const char* name = JS_ToCString(ctx, argv[0]);
  if (!name) {
    return JS_UNDEFINED;
  }

  // Convert name to lowercase for case-insensitive deletion
  size_t name_len = strlen(name);
  char* lower_name = malloc(name_len + 1);
  for (size_t i = 0; i < name_len; i++) {
    lower_name[i] = (char)tolower((unsigned char)name[i]);
  }
  lower_name[name_len] = '\0';

  JSValue headers_map = JS_GetPropertyStr(ctx, this_val, "_headers");
  JSAtom atom = JS_NewAtom(ctx, lower_name);
  JS_DeleteProperty(ctx, headers_map, atom, 0);
  JS_FreeAtom(ctx, atom);

  JS_FreeValue(ctx, headers_map);
  JS_FreeCString(ctx, name);
  free(lower_name);

  return JS_UNDEFINED;
}

static int headers_copy_from_jsobject(JSContext* ctx, JSValue headers_map, JSValueConst source) {
  JSPropertyEnum* tab = NULL;
  uint32_t len = 0;

  if (JS_GetOwnPropertyNames(ctx, &tab, &len, source, JS_GPN_STRING_MASK) != 0) {
    return -1;
  }

  for (uint32_t i = 0; i < len; i++) {
    JSAtom atom = tab[i].atom;
    JSValue key_val = JS_AtomToString(ctx, atom);
    if (JS_IsException(key_val)) {
      JS_FreeAtom(ctx, atom);
      js_free(ctx, tab);
      return -1;
    }

    const char* key_str = JS_ToCString(ctx, key_val);
    if (!key_str) {
      JS_FreeValue(ctx, key_val);
      JS_FreeAtom(ctx, atom);
      js_free(ctx, tab);
      return -1;
    }

    size_t key_len = strlen(key_str);
    char* lower_key = malloc(key_len + 1);
    if (!lower_key) {
      JS_FreeCString(ctx, key_str);
      JS_FreeValue(ctx, key_val);
      JS_FreeAtom(ctx, atom);
      js_free(ctx, tab);
      return -1;
    }

    for (size_t j = 0; j < key_len; j++) {
      lower_key[j] = (char)tolower((unsigned char)key_str[j]);
    }
    lower_key[key_len] = '\0';

    JS_FreeCString(ctx, key_str);
    JS_FreeValue(ctx, key_val);

    // Skip internal properties and methods
    if (strcmp(lower_key, "_headers") == 0) {
      free(lower_key);
      JS_FreeAtom(ctx, atom);
      continue;
    }

    JSValue value = JS_GetProperty(ctx, source, atom);
    if (JS_IsException(value)) {
      free(lower_key);
      JS_FreeAtom(ctx, atom);
      js_free(ctx, tab);
      return -1;
    }

    if (JS_IsFunction(ctx, value)) {
      JS_FreeValue(ctx, value);
      free(lower_key);
      JS_FreeAtom(ctx, atom);
      continue;
    }

    JSValue value_str = JS_ToString(ctx, value);
    JS_FreeValue(ctx, value);
    if (JS_IsException(value_str)) {
      free(lower_key);
      JS_FreeAtom(ctx, atom);
      js_free(ctx, tab);
      return -1;
    }

    JS_DefinePropertyValueStr(ctx, headers_map, lower_key, value_str, JS_PROP_C_W_E);
    free(lower_key);
    JS_FreeAtom(ctx, atom);
  }

  js_free(ctx, tab);
  return 0;
}

static int headers_copy_from_sequence(JSContext* ctx, JSValue headers_map, JSValueConst source) {
  JSValue length_val = JS_GetPropertyStr(ctx, source, "length");
  if (JS_IsException(length_val)) {
    return -1;
  }

  uint32_t length = 0;
  JS_ToUint32(ctx, &length, length_val);
  JS_FreeValue(ctx, length_val);

  for (uint32_t i = 0; i < length; i++) {
    JSValue entry = JS_GetPropertyUint32(ctx, source, i);
    if (JS_IsException(entry)) {
      return -1;
    }

    if (!JS_IsArray(ctx, entry)) {
      JS_FreeValue(ctx, entry);
      continue;
    }

    JSValue key_val = JS_GetPropertyUint32(ctx, entry, 0);
    JSValue value_val = JS_GetPropertyUint32(ctx, entry, 1);

    if (JS_IsException(key_val) || JS_IsException(value_val)) {
      JS_FreeValue(ctx, entry);
      if (!JS_IsException(key_val)) {
        JS_FreeValue(ctx, key_val);
      }
      if (!JS_IsException(value_val)) {
        JS_FreeValue(ctx, value_val);
      }
      return -1;
    }

    JSValue key_str_val = JS_ToString(ctx, key_val);
    JS_FreeValue(ctx, key_val);
    if (JS_IsException(key_str_val)) {
      JS_FreeValue(ctx, value_val);
      JS_FreeValue(ctx, entry);
      return -1;
    }

    const char* key_str = JS_ToCString(ctx, key_str_val);
    if (!key_str) {
      JS_FreeValue(ctx, key_str_val);
      JS_FreeValue(ctx, value_val);
      JS_FreeValue(ctx, entry);
      return -1;
    }

    size_t key_len = strlen(key_str);
    char* lower_key = malloc(key_len + 1);
    if (!lower_key) {
      JS_FreeCString(ctx, key_str);
      JS_FreeValue(ctx, key_str_val);
      JS_FreeValue(ctx, value_val);
      JS_FreeValue(ctx, entry);
      return -1;
    }
    for (size_t j = 0; j < key_len; j++) {
      lower_key[j] = (char)tolower((unsigned char)key_str[j]);
    }
    lower_key[key_len] = '\0';

    JS_FreeCString(ctx, key_str);
    JS_FreeValue(ctx, key_str_val);

    JSValue value_str_val = JS_ToString(ctx, value_val);
    JS_FreeValue(ctx, value_val);
    if (JS_IsException(value_str_val)) {
      free(lower_key);
      JS_FreeValue(ctx, entry);
      return -1;
    }

    const char* value_str = JS_ToCString(ctx, value_str_val);
    if (!value_str) {
      JS_FreeValue(ctx, value_str_val);
      free(lower_key);
      JS_FreeValue(ctx, entry);
      return -1;
    }

    JS_DefinePropertyValueStr(ctx, headers_map, lower_key, JS_NewString(ctx, value_str), JS_PROP_C_W_E);

    JS_FreeCString(ctx, value_str);
    JS_FreeValue(ctx, value_str_val);
    JS_FreeValue(ctx, entry);
    free(lower_key);
  }

  return 0;
}

static JSValue headers_create(JSContext* ctx, JSValueConst init) {
  JSValue obj = JS_NewObject(ctx);
  if (JS_IsException(obj)) {
    return obj;
  }

  JSValue headers_map = JS_NewObject(ctx);
  if (JS_IsException(headers_map)) {
    JS_FreeValue(ctx, obj);
    return headers_map;
  }

  if (!JS_IsUndefined(init) && JS_IsArray(ctx, init)) {
    if (headers_copy_from_sequence(ctx, headers_map, init) != 0) {
      JS_FreeValue(ctx, headers_map);
      JS_FreeValue(ctx, obj);
      return JS_EXCEPTION;
    }
  } else if (!JS_IsUndefined(init) && JS_IsObject(init)) {
    JSValue existing_map = JS_GetPropertyStr(ctx, init, "_headers");
    int copy_result = 0;
    if (!JS_IsException(existing_map) && JS_IsObject(existing_map)) {
      copy_result = headers_copy_from_jsobject(ctx, headers_map, existing_map);
    } else {
      copy_result = headers_copy_from_jsobject(ctx, headers_map, init);
    }

    if (!JS_IsException(existing_map)) {
      JS_FreeValue(ctx, existing_map);
    }

    if (copy_result != 0) {
      JS_FreeValue(ctx, headers_map);
      JS_FreeValue(ctx, obj);
      return JS_EXCEPTION;
    }
  }

  JS_SetPropertyStr(ctx, obj, "_headers", headers_map);

  JSValue global = JS_GetGlobalObject(ctx);
  JSValue ctor = JS_GetPropertyStr(ctx, global, "Headers");
  JSValue proto = JS_GetPropertyStr(ctx, ctor, "prototype");
  if (JS_IsObject(proto)) {
    JS_SetPrototype(ctx, obj, proto);
  }
  JS_FreeValue(ctx, proto);
  JS_FreeValue(ctx, ctor);
  JS_FreeValue(ctx, global);

  return obj;
}

static JSValue headers_create_iterator(JSContext* ctx, JSValueConst headers_map, jsrt_headers_iterator_kind_t kind) {
  JSPropertyEnum* tab = NULL;
  uint32_t len = 0;

  if (JS_GetOwnPropertyNames(ctx, &tab, &len, headers_map, JS_GPN_STRING_MASK) != 0) {
    return JS_EXCEPTION;
  }

  JSValue array = JS_NewArray(ctx);
  uint32_t index = 0;
  uint32_t i = 0;

  for (; i < len; i++) {
    JSAtom atom = tab[i].atom;
    // The atom is a string atom: AtomToString already yields the JS string.
    // Avoid the ToCString -> NewString round trip (two heap allocations) that
    // the old code performed for both key and value on every entry.
    JSValue key_js = JS_AtomToString(ctx, atom);
    if (JS_IsException(key_js)) {
      JS_FreeAtom(ctx, atom);
      goto error;
    }

    JSValue value = JS_GetProperty(ctx, headers_map, atom);
    if (JS_IsException(value)) {
      JS_FreeValue(ctx, key_js);
      JS_FreeAtom(ctx, atom);
      goto error;
    }
    JSValue value_js = JS_ToString(ctx, value);
    JS_FreeValue(ctx, value);
    if (JS_IsException(value_js)) {
      JS_FreeValue(ctx, key_js);
      JS_FreeAtom(ctx, atom);
      goto error;
    }

    int rc = 0;
    switch (kind) {
      case JSRT_HEADERS_ITERATOR_KEYS:
        rc = JS_DefinePropertyValueUint32(ctx, array, index++, key_js, JS_PROP_C_W_E);
        JS_FreeValue(ctx, value_js);
        break;
      case JSRT_HEADERS_ITERATOR_VALUES:
        JS_FreeValue(ctx, key_js);
        rc = JS_DefinePropertyValueUint32(ctx, array, index++, value_js, JS_PROP_C_W_E);
        break;
      case JSRT_HEADERS_ITERATOR_ENTRIES: {
        JSValue pair = JS_NewArray(ctx);
        if (JS_IsException(pair)) {
          JS_FreeValue(ctx, key_js);
          JS_FreeValue(ctx, value_js);
          JS_FreeAtom(ctx, atom);
          goto error;
        }
        if (JS_DefinePropertyValueUint32(ctx, pair, 0, key_js, JS_PROP_C_W_E) < 0 ||
            JS_DefinePropertyValueUint32(ctx, pair, 1, value_js, JS_PROP_C_W_E) < 0) {
          JS_FreeValue(ctx, pair);
          JS_FreeAtom(ctx, atom);
          goto error;
        }
        rc = JS_DefinePropertyValueUint32(ctx, array, index++, pair, JS_PROP_C_W_E);
        break;
      }
    }

    JS_FreeAtom(ctx, atom);

    if (rc < 0) {
      goto error;
    }
  }

  js_free(ctx, tab);

  JSValue global = JS_GetGlobalObject(ctx);
  JSValue symbol_obj = JS_GetPropertyStr(ctx, global, "Symbol");
  JSValue iterator_symbol = JS_GetPropertyStr(ctx, symbol_obj, "iterator");
  JS_FreeValue(ctx, symbol_obj);
  JS_FreeValue(ctx, global);

  JSAtom iterator_atom = JS_ValueToAtom(ctx, iterator_symbol);
  JSValue iterator_method = JS_UNDEFINED;
  if (iterator_atom != JS_ATOM_NULL) {
    iterator_method = JS_GetProperty(ctx, array, iterator_atom);
    JS_FreeAtom(ctx, iterator_atom);
  }

  JS_FreeValue(ctx, iterator_symbol);

  if (!JS_IsFunction(ctx, iterator_method)) {
    JS_FreeValue(ctx, iterator_method);
    JS_FreeValue(ctx, array);
    return JS_ThrowTypeError(ctx, "Iterator method unavailable");
  }

  JSValue iterator = JS_Call(ctx, iterator_method, array, 0, NULL);
  JS_FreeValue(ctx, iterator_method);
  JS_FreeValue(ctx, array);
  return iterator;

error:
  if (tab) {
    for (; i < len; i++) {
      JS_FreeAtom(ctx, tab[i].atom);
    }
    js_free(ctx, tab);
  }
  JS_FreeValue(ctx, array);
  return JS_EXCEPTION;
}

static JSValue headers_entries(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue headers_map = JS_GetPropertyStr(ctx, this_val, "_headers");
  JSValue iterator = headers_create_iterator(ctx, headers_map, JSRT_HEADERS_ITERATOR_ENTRIES);
  JS_FreeValue(ctx, headers_map);
  return iterator;
}

static JSValue headers_keys(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue headers_map = JS_GetPropertyStr(ctx, this_val, "_headers");
  JSValue iterator = headers_create_iterator(ctx, headers_map, JSRT_HEADERS_ITERATOR_KEYS);
  JS_FreeValue(ctx, headers_map);
  return iterator;
}

static JSValue headers_values(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue headers_map = JS_GetPropertyStr(ctx, this_val, "_headers");
  JSValue iterator = headers_create_iterator(ctx, headers_map, JSRT_HEADERS_ITERATOR_VALUES);
  JS_FreeValue(ctx, headers_map);
  return iterator;
}

static JSValue headers_for_each(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
    return JS_ThrowTypeError(ctx, "Callback must be a function");
  }

  JSValue headers_map = JS_GetPropertyStr(ctx, this_val, "_headers");
  JSPropertyEnum* tab = NULL;
  uint32_t len = 0;

  if (JS_GetOwnPropertyNames(ctx, &tab, &len, headers_map, JS_GPN_STRING_MASK) != 0) {
    JS_FreeValue(ctx, headers_map);
    return JS_EXCEPTION;
  }

  JSValueConst callback = argv[0];
  JSValueConst this_arg = (argc > 1) ? argv[1] : JS_UNDEFINED;

  for (uint32_t i = 0; i < len; i++) {
    JSAtom atom = tab[i].atom;
    JSValue key_val = JS_AtomToString(ctx, atom);
    if (JS_IsException(key_val)) {
      JS_FreeAtom(ctx, atom);
      js_free(ctx, tab);
      JS_FreeValue(ctx, headers_map);
      return JS_EXCEPTION;
    }

    JSValue key_str = JS_ToString(ctx, key_val);
    JS_FreeValue(ctx, key_val);
    if (JS_IsException(key_str)) {
      JS_FreeAtom(ctx, atom);
      js_free(ctx, tab);
      JS_FreeValue(ctx, headers_map);
      return JS_EXCEPTION;
    }

    JSValue value = JS_GetProperty(ctx, headers_map, atom);
    if (JS_IsException(value)) {
      JS_FreeValue(ctx, key_str);
      JS_FreeAtom(ctx, atom);
      js_free(ctx, tab);
      JS_FreeValue(ctx, headers_map);
      return JS_EXCEPTION;
    }

    JSValue value_str = JS_ToString(ctx, value);
    JS_FreeValue(ctx, value);
    if (JS_IsException(value_str)) {
      JS_FreeValue(ctx, key_str);
      JS_FreeAtom(ctx, atom);
      js_free(ctx, tab);
      JS_FreeValue(ctx, headers_map);
      return JS_EXCEPTION;
    }

    JSValue args[3];
    args[0] = JS_DupValue(ctx, value_str);
    args[1] = JS_DupValue(ctx, key_str);
    args[2] = JS_DupValue(ctx, this_val);

    JSValue result = JS_Call(ctx, callback, this_arg, 3, (JSValueConst*)args);

    JS_FreeValue(ctx, args[0]);
    JS_FreeValue(ctx, args[1]);
    JS_FreeValue(ctx, args[2]);

    JS_FreeValue(ctx, value_str);
    JS_FreeValue(ctx, key_str);
    JS_FreeAtom(ctx, atom);

    if (JS_IsException(result)) {
      js_free(ctx, tab);
      JS_FreeValue(ctx, headers_map);
      return result;
    }
    JS_FreeValue(ctx, result);
  }

  js_free(ctx, tab);
  JS_FreeValue(ctx, headers_map);
  return JS_UNDEFINED;
}

static JSValue headers_symbol_iterator(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  return headers_entries(ctx, this_val, argc, argv);
}

// Convert a JS body value (string, ArrayBuffer, Blob-like, null/undefined)
// into an ArrayBuffer and store it on `obj` as `_body_buffer`. Also resets
// `_body` to undefined and `_bodyUsed` to false.
//
// Returns 0 on success, -1 on failure (JS exception is set on failure).
static int jsrt_store_body_as_arraybuffer(JSContext* ctx, JSValue obj, JSValueConst body_val) {
  JSValue body_ab;

  if (JS_IsUndefined(body_val) || JS_IsNull(body_val)) {
    body_ab = JS_NewArrayBufferCopy(ctx, NULL, 0);
  } else {
    // Check for Blob-like object with _buffer property first (Blob/File in
    // jsrt store their data on _buffer as an ArrayBuffer). We must check
    // this BEFORE jsrt_to_bytes, otherwise the helper's JS_ToString fallback
    // would stringify the Blob to "[object Object]".
    JSValue inner_buf = JS_GetPropertyStr(ctx, body_val, "_buffer");
    if (!JS_IsException(inner_buf) && !JS_IsUndefined(inner_buf) && !JS_IsNull(inner_buf)) {
      size_t inner_size = 0;
      uint8_t* inner_data = NULL;
      // Only call JS_GetArrayBuffer on a real ArrayBuffer: QuickJS-NG/turbo
      // throw a TypeError ("ArrayBuffer object expected") otherwise, which
      // would linger in the context since this path still returns success.
      if (JS_IsArrayBuffer(inner_buf)) {
        inner_data = JS_GetArrayBuffer(ctx, &inner_size, inner_buf);
      }
      if (inner_data) {
        body_ab = JS_NewArrayBufferCopy(ctx, inner_data, inner_size);
      } else {
        body_ab = JS_NewArrayBufferCopy(ctx, NULL, 0);
      }
    } else {
      // JS_GetPropertyStr for "_buffer" may itself have thrown (e.g. a Proxy
      // getter); clear that pending exception before continuing so it cannot
      // linger and corrupt unrelated later operations.
      if (JS_IsException(inner_buf)) {
        JSValue exc = JS_GetException(ctx);
        JS_FreeValue(ctx, exc);
      }
      // Use the unified helper to handle String/TypedArray/DataView/
      // ArrayBuffer/fallback uniformly. This fixes the previous fallthrough
      // bug where a TypedArray would slip through JS_GetArrayBuffer (which
      // returns NULL for typed arrays) into the wrong JS_ToString path.
      jsrt_bytes_t bytes;
      if (jsrt_to_bytes(ctx, &bytes, body_val) != 0 || bytes.start == NULL) {
        JS_FreeValue(ctx, inner_buf);
        return -1;
      }
      body_ab = JS_NewArrayBufferCopy(ctx, bytes.start, bytes.length);
      jsrt_bytes_free(ctx, &bytes);
    }
    JS_FreeValue(ctx, inner_buf);
  }

  if (JS_IsException(body_ab)) {
    return -1;
  }

  JS_SetPropertyStr(ctx, obj, "_body_buffer", body_ab);
  JS_SetPropertyStr(ctx, obj, "_body", JS_UNDEFINED);
  JS_SetPropertyStr(ctx, obj, "_bodyUsed", JS_FALSE);
  return 0;
}

// Helper: build a fulfilled Promise(value).
// 用引擎原生 JS_NewSettledPromise（内部直接使用 ctx->promise_ctor），
// 省去每请求两次全局属性查找 + 一次 JS_Call；语义与 Promise.resolve(v)
// 一致且不受全局 Promise 篡改影响。
static JSValue jsrt_resolved_promise(JSContext* ctx, JSValueConst value) {
  return JS_NewSettledPromise(ctx, false, value);
}

// formData() body method — FormData parsing is not implemented; resolves with
// an empty FormData-like object so callers that don't inspect the contents
// still get a fulfilled promise.
static JSValue body_formdata_method(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue used = JS_GetPropertyStr(ctx, this_val, "_bodyUsed");
  int is_used = JS_ToBool(ctx, used);
  JS_FreeValue(ctx, used);
  if (is_used) {
    JSValue resolving_funcs[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving_funcs);
    if (!JS_IsException(promise)) {
      JSValue error = JS_NewError(ctx);
      JS_SetPropertyStr(ctx, error, "message", JS_NewString(ctx, "Body already used"));
      JS_Call(ctx, resolving_funcs[1], JS_UNDEFINED, 1, &error);
      JS_FreeValue(ctx, error);
      JS_FreeValue(ctx, resolving_funcs[0]);
      JS_FreeValue(ctx, resolving_funcs[1]);
    }
    return promise;
  }
  JS_SetPropertyStr(ctx, this_val, "_bodyUsed", JS_TRUE);

  JSValue formdata = JS_NewObject(ctx);
  JSValue promise = jsrt_resolved_promise(ctx, formdata);
  JS_FreeValue(ctx, formdata);
  return promise;
}

// Request.clone() — returns a new Request with shared body buffer but
// independent bodyUsed. Throws TypeError if body already used.
static JSValue request_clone_method(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue used = JS_GetPropertyStr(ctx, this_val, "_bodyUsed");
  int is_used = JS_ToBool(ctx, used);
  JS_FreeValue(ctx, used);
  if (is_used) {
    return JS_ThrowTypeError(ctx, "Cannot clone: body already used");
  }

  JSValue clone = JS_NewObject(ctx);
  if (JS_IsException(clone))
    return clone;

  const char* props[] = {"url", "method", "cache", "credentials", "destination",
                         "integrity", "keepalive", "mode", "redirect", "referrer",
                         "referrerPolicy"};
  for (size_t i = 0; i < sizeof(props) / sizeof(props[0]); i++) {
    JSValue val = JS_GetPropertyStr(ctx, this_val, props[i]);
    if (!JS_IsException(val) && !JS_IsUndefined(val)) {
      JS_SetPropertyStr(ctx, clone, props[i], val);  // takes ownership
    } else {
      JS_FreeValue(ctx, val);
    }
  }

  // Share headers (dup so both keep a reference)
  JSValue headers = JS_GetPropertyStr(ctx, this_val, "headers");
  if (!JS_IsException(headers) && !JS_IsUndefined(headers) && !JS_IsNull(headers)) {
    JS_SetPropertyStr(ctx, clone, "headers", JS_DupValue(ctx, headers));
  } else {
    JS_SetPropertyStr(ctx, clone, "headers", JS_NewObject(ctx));
  }
  JS_FreeValue(ctx, headers);

  // Share signal (dup) or null
  JSValue signal = JS_GetPropertyStr(ctx, this_val, "signal");
  if (!JS_IsException(signal) && !JS_IsUndefined(signal) && !JS_IsNull(signal)) {
    JS_SetPropertyStr(ctx, clone, "signal", JS_DupValue(ctx, signal));
  } else {
    JS_SetPropertyStr(ctx, clone, "signal", JS_NULL);
  }
  JS_FreeValue(ctx, signal);

  // Share body buffer
  JSValue body_buf = JS_GetPropertyStr(ctx, this_val, "_body_buffer");
  if (!JS_IsException(body_buf) && !JS_IsNull(body_buf) && !JS_IsUndefined(body_buf)) {
    JS_SetPropertyStr(ctx, clone, "_body_buffer", JS_DupValue(ctx, body_buf));
  } else {
    JS_SetPropertyStr(ctx, clone, "_body_buffer", JS_NewArrayBuffer(ctx, NULL, 0, NULL, NULL, 0));
  }
  JS_FreeValue(ctx, body_buf);

  JS_SetPropertyStr(ctx, clone, "_body", JS_UNDEFINED);
  JS_SetPropertyStr(ctx, clone, "_bodyUsed", JS_FALSE);
  JS_SetPropertyStr(ctx, clone, "body", JS_NULL);

  // Install text/json/arrayBuffer/blob/clone + bodyUsed getter
  jsrt_response_install_methods(ctx, clone);
  // Override clone() with the Request-specific implementation
  JS_SetPropertyStr(ctx, clone, "clone", JS_NewCFunction(ctx, request_clone_method, "clone", 0));
  // Add formData()
  JS_SetPropertyStr(ctx, clone, "formData", JS_NewCFunction(ctx, body_formdata_method, "formData", 0));

  return clone;
}

// Request class implementation
static JSValue request_constructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  if (JS_IsUndefined(new_target)) {
    return JS_ThrowTypeError(ctx, "Request constructor must be called with 'new'");
  }

  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "Request constructor requires a URL argument");
  }

  JSValue obj = JS_NewObject(ctx);
  if (JS_IsException(obj)) {
    return obj;
  }

  // URL: accept a string or an existing Request (copy its url).
  JSValue url_val = JS_NewString(ctx, "");
  if (JS_IsObject(argv[0]) && !JS_IsArray(ctx, argv[0])) {
    JSValue existing_url = JS_GetPropertyStr(ctx, argv[0], "url");
    if (JS_IsString(existing_url)) {
      JS_FreeValue(ctx, url_val);
      url_val = existing_url;
    } else {
      JS_FreeValue(ctx, existing_url);
    }
  } else {
    JSValue converted = JS_ToString(ctx, argv[0]);
    if (JS_IsException(converted)) {
      JS_FreeValue(ctx, url_val);
      JS_FreeValue(ctx, obj);
      return converted;
    }
    JS_FreeValue(ctx, url_val);
    url_val = converted;
  }
  JS_SetPropertyStr(ctx, obj, "url", url_val);  // takes ownership

  // Option defaults (WHATWG Fetch standard)
  JSValue method_val = JS_NewString(ctx, "GET");
  JSValue cache_val = JS_NewString(ctx, "default");
  JSValue credentials_val = JS_NewString(ctx, "same-origin");
  JSValue destination_val = JS_NewString(ctx, "empty");
  JSValue integrity_val = JS_NewString(ctx, "");
  JSValue keepalive_val = JS_FALSE;
  JSValue mode_val = JS_NewString(ctx, "cors");
  JSValue redirect_val = JS_NewString(ctx, "follow");
  JSValue referrer_val = JS_NewString(ctx, "about:client");
  JSValue referrer_policy_val = JS_NewString(ctx, "");
  JSValue signal_val = JS_NULL;
  JSValue body_val = JS_UNDEFINED;
  JSValue headers_init = JS_UNDEFINED;

  // If the first arg is an existing Request, inherit its options.
  if (JS_IsObject(argv[0]) && !JS_IsArray(ctx, argv[0])) {
    JSValue src_method = JS_GetPropertyStr(ctx, argv[0], "method");
    if (JS_IsString(src_method)) {
      JS_FreeValue(ctx, method_val);
      method_val = JS_DupValue(ctx, src_method);
    }
    JS_FreeValue(ctx, src_method);

    JSValue src_headers = JS_GetPropertyStr(ctx, argv[0], "headers");
    if (!JS_IsUndefined(src_headers) && !JS_IsNull(src_headers)) {
      JS_FreeValue(ctx, headers_init);
      headers_init = JS_DupValue(ctx, src_headers);
    }
    JS_FreeValue(ctx, src_headers);

    JSValue src_signal = JS_GetPropertyStr(ctx, argv[0], "signal");
    if (!JS_IsUndefined(src_signal) && !JS_IsNull(src_signal)) {
      JS_FreeValue(ctx, signal_val);
      signal_val = JS_DupValue(ctx, src_signal);
    }
    JS_FreeValue(ctx, src_signal);

    // Inherit other Request properties
    const char* opt_props[] = {"cache", "credentials", "destination", "integrity",
                               "keepalive", "mode", "redirect", "referrer", "referrerPolicy"};
    JSValue* opt_targets[] = {&cache_val, &credentials_val, &destination_val, &integrity_val,
                              &keepalive_val, &mode_val, &redirect_val, &referrer_val,
                              &referrer_policy_val};
    for (size_t i = 0; i < sizeof(opt_props) / sizeof(opt_props[0]); i++) {
      JSValue v = JS_GetPropertyStr(ctx, argv[0], opt_props[i]);
      if (!JS_IsUndefined(v) && !JS_IsNull(v)) {
        JS_FreeValue(ctx, *opt_targets[i]);
        *opt_targets[i] = JS_DupValue(ctx, v);
      }
      JS_FreeValue(ctx, v);
    }
  }

  // Parse options object (overrides inherited values)
  if (argc >= 2 && JS_IsObject(argv[1])) {
    JSValue opt;

    opt = JS_GetPropertyStr(ctx, argv[1], "method");
    if (JS_IsString(opt)) {
      JS_FreeValue(ctx, method_val);
      method_val = JS_DupValue(ctx, opt);
    }
    JS_FreeValue(ctx, opt);

    opt = JS_GetPropertyStr(ctx, argv[1], "cache");
    if (JS_IsString(opt)) {
      JS_FreeValue(ctx, cache_val);
      cache_val = JS_DupValue(ctx, opt);
    }
    JS_FreeValue(ctx, opt);

    opt = JS_GetPropertyStr(ctx, argv[1], "credentials");
    if (JS_IsString(opt)) {
      JS_FreeValue(ctx, credentials_val);
      credentials_val = JS_DupValue(ctx, opt);
    }
    JS_FreeValue(ctx, opt);

    opt = JS_GetPropertyStr(ctx, argv[1], "destination");
    if (JS_IsString(opt)) {
      JS_FreeValue(ctx, destination_val);
      destination_val = JS_DupValue(ctx, opt);
    }
    JS_FreeValue(ctx, opt);

    opt = JS_GetPropertyStr(ctx, argv[1], "integrity");
    if (JS_IsString(opt)) {
      JS_FreeValue(ctx, integrity_val);
      integrity_val = JS_DupValue(ctx, opt);
    }
    JS_FreeValue(ctx, opt);

    opt = JS_GetPropertyStr(ctx, argv[1], "keepalive");
    if (JS_IsBool(opt)) {
      JS_FreeValue(ctx, keepalive_val);
      keepalive_val = JS_DupValue(ctx, opt);
    }
    JS_FreeValue(ctx, opt);

    opt = JS_GetPropertyStr(ctx, argv[1], "mode");
    if (JS_IsString(opt)) {
      JS_FreeValue(ctx, mode_val);
      mode_val = JS_DupValue(ctx, opt);
    }
    JS_FreeValue(ctx, opt);

    opt = JS_GetPropertyStr(ctx, argv[1], "redirect");
    if (JS_IsString(opt)) {
      JS_FreeValue(ctx, redirect_val);
      redirect_val = JS_DupValue(ctx, opt);
    }
    JS_FreeValue(ctx, opt);

    opt = JS_GetPropertyStr(ctx, argv[1], "referrer");
    if (JS_IsString(opt)) {
      JS_FreeValue(ctx, referrer_val);
      referrer_val = JS_DupValue(ctx, opt);
    }
    JS_FreeValue(ctx, opt);

    opt = JS_GetPropertyStr(ctx, argv[1], "referrerPolicy");
    if (JS_IsString(opt)) {
      JS_FreeValue(ctx, referrer_policy_val);
      referrer_policy_val = JS_DupValue(ctx, opt);
    }
    JS_FreeValue(ctx, opt);

    opt = JS_GetPropertyStr(ctx, argv[1], "signal");
    if (!JS_IsUndefined(opt) && !JS_IsNull(opt)) {
      JS_FreeValue(ctx, signal_val);
      signal_val = JS_DupValue(ctx, opt);
    }
    JS_FreeValue(ctx, opt);

    opt = JS_GetPropertyStr(ctx, argv[1], "headers");
    if (!JS_IsUndefined(opt) && !JS_IsNull(opt)) {
      JS_FreeValue(ctx, headers_init);
      headers_init = JS_DupValue(ctx, opt);
    }
    JS_FreeValue(ctx, opt);

    opt = JS_GetPropertyStr(ctx, argv[1], "body");
    if (!JS_IsUndefined(opt) && !JS_IsNull(opt)) {
      body_val = JS_DupValue(ctx, opt);
    }
    JS_FreeValue(ctx, opt);
  }

  // Set all properties (these take ownership of the JSValues)
  JS_SetPropertyStr(ctx, obj, "method", method_val);
  JS_SetPropertyStr(ctx, obj, "cache", cache_val);
  JS_SetPropertyStr(ctx, obj, "credentials", credentials_val);
  JS_SetPropertyStr(ctx, obj, "destination", destination_val);
  JS_SetPropertyStr(ctx, obj, "integrity", integrity_val);
  JS_SetPropertyStr(ctx, obj, "keepalive", keepalive_val);
  JS_SetPropertyStr(ctx, obj, "mode", mode_val);
  JS_SetPropertyStr(ctx, obj, "redirect", redirect_val);
  JS_SetPropertyStr(ctx, obj, "referrer", referrer_val);
  JS_SetPropertyStr(ctx, obj, "referrerPolicy", referrer_policy_val);
  JS_SetPropertyStr(ctx, obj, "signal", signal_val);

  // Headers
  JSValue headers_obj = headers_create(ctx, headers_init);
  if (!JS_IsUndefined(headers_init)) {
    JS_FreeValue(ctx, headers_init);
  }
  if (JS_IsException(headers_obj)) {
    JS_FreeValue(ctx, obj);
    return headers_obj;
  }
  JS_SetPropertyStr(ctx, obj, "headers", headers_obj);

  // Body: convert to ArrayBuffer and store as _body_buffer.
  // For GET/HEAD requests the body is ignored per spec.
  JSValueConst body_arg = body_val;
  if (jsrt_store_body_as_arraybuffer(ctx, obj, body_arg) != 0) {
    JS_FreeValue(ctx, body_val);
    JS_FreeValue(ctx, obj);
    return JS_EXCEPTION;
  }
  JS_FreeValue(ctx, body_val);

  // body property (ReadableStream not supported → null)
  JS_SetPropertyStr(ctx, obj, "body", JS_NULL);

  // Install body-reading methods (text/json/arrayBuffer/blob/clone + bodyUsed
  // getter) then override clone() with the Request-specific version and add
  // formData().
  jsrt_response_install_methods(ctx, obj);
  JS_SetPropertyStr(ctx, obj, "clone", JS_NewCFunction(ctx, request_clone_method, "clone", 0));
  JS_SetPropertyStr(ctx, obj, "formData", JS_NewCFunction(ctx, body_formdata_method, "formData", 0));

  return obj;
}

// Response class implementation
static JSValue response_constructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  if (JS_IsUndefined(new_target)) {
    return JS_ThrowTypeError(ctx, "Response constructor must be called with 'new'");
  }

  JSValue obj = JS_NewObject(ctx);
  if (JS_IsException(obj)) {
    return obj;
  }

  int status_code = 200;
  JSValue status_text_val = JS_UNDEFINED;
  JSValue headers_init = JS_UNDEFINED;

  if (argc >= 2 && JS_IsObject(argv[1])) {
    JSValue status_val = JS_GetPropertyStr(ctx, argv[1], "status");
    if (JS_IsNumber(status_val)) {
      JS_ToInt32(ctx, &status_code, status_val);
    }
    JS_FreeValue(ctx, status_val);

    status_text_val = JS_GetPropertyStr(ctx, argv[1], "statusText");

    headers_init = JS_GetPropertyStr(ctx, argv[1], "headers");
    if (JS_IsException(headers_init)) {
      JS_FreeValue(ctx, obj);
      return headers_init;
    }
  }

  JSValue headers_obj = headers_create(ctx, headers_init);
  if (!JS_IsUndefined(headers_init)) {
    JS_FreeValue(ctx, headers_init);
  }
  if (JS_IsException(headers_obj)) {
    JS_FreeValue(ctx, obj);
    return headers_obj;
  }

  JS_SetPropertyStr(ctx, obj, "headers", headers_obj);

  JSValue status_val = JS_NewInt32(ctx, status_code);
  JS_SetPropertyStr(ctx, obj, "status", status_val);
  JS_SetPropertyStr(ctx, obj, "ok", JS_NewBool(ctx, status_code >= 200 && status_code < 300));

  JSValue status_text_js = JS_NewString(ctx, "OK");
  if (!JS_IsUndefined(status_text_val)) {
    JSValue converted = JS_ToString(ctx, status_text_val);
    JS_FreeValue(ctx, status_text_val);
    if (JS_IsException(converted)) {
      JS_FreeValue(ctx, obj);
      return converted;
    }
    JS_FreeValue(ctx, status_text_js);
    status_text_js = converted;
  }

  JS_SetPropertyStr(ctx, obj, "statusText", status_text_js);

  // Convert body to ArrayBuffer (_body_buffer) so that arrayBuffer()/blob()
  // return the correct types instead of falling back to text().
  JSValueConst body_arg = (argc >= 1 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) ? argv[0] : JS_UNDEFINED;
  if (jsrt_store_body_as_arraybuffer(ctx, obj, body_arg) != 0) {
    JS_FreeValue(ctx, obj);
    return JS_EXCEPTION;
  }

  // Standard Response properties
  JS_SetPropertyStr(ctx, obj, "url", JS_NewString(ctx, ""));
  JS_SetPropertyStr(ctx, obj, "type", JS_NewString(ctx, "basic"));
  JS_SetPropertyStr(ctx, obj, "redirected", JS_FALSE);
  JS_SetPropertyStr(ctx, obj, "body", JS_NULL);

  // trailer: Promise<Headers> — resolve immediately with an empty Headers
  // object since this implementation buffers the full body.
  {
    JSValue trailer_headers = JS_NewObject(ctx);
    JSValue trailer_promise = jsrt_resolved_promise(ctx, trailer_headers);
    JS_SetPropertyStr(ctx, obj, "trailer", trailer_promise);
    JS_FreeValue(ctx, trailer_headers);
  }

  // Install text/json/arrayBuffer/blob/clone + read-only bodyUsed getter.
  jsrt_response_install_methods(ctx, obj);

  return obj;
}

// Response.redirect(url, status=302) — static method
static JSValue response_redirect_static(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "Response.redirect requires a URL argument");
  }

  JSValue url_str = JS_ToString(ctx, argv[0]);
  if (JS_IsException(url_str))
    return url_str;

  int status = 302;
  if (argc >= 2 && JS_IsNumber(argv[1])) {
    JS_ToInt32(ctx, &status, argv[1]);
  }

  if (status != 301 && status != 302 && status != 303 && status != 307 && status != 308) {
    JS_FreeValue(ctx, url_str);
    return JS_ThrowRangeError(ctx, "Invalid redirect status code");
  }

  const char* status_text = "";
  switch (status) {
    case 301: status_text = "Moved Permanently"; break;
    case 302: status_text = "Found"; break;
    case 303: status_text = "See Other"; break;
    case 307: status_text = "Temporary Redirect"; break;
    case 308: status_text = "Permanent Redirect"; break;
  }

  JSValue init = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, init, "status", JS_NewInt32(ctx, status));
  JS_SetPropertyStr(ctx, init, "statusText", JS_NewString(ctx, status_text));

  JSValue headers = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, headers, "location", JS_DupValue(ctx, url_str));
  JS_SetPropertyStr(ctx, init, "headers", headers);

  // new Response(null, init)
  JSValue args[2] = {JS_NULL, init};
  JSValue result = JS_CallConstructor(ctx, this_val, 2, args);

  JS_FreeValue(ctx, init);
  JS_FreeValue(ctx, url_str);
  return result;
}

// Response.error() — static method, creates an error response
static JSValue response_error_static(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue result = JS_CallConstructor(ctx, this_val, 0, NULL);
  if (JS_IsException(result))
    return result;

  // Per spec: type="error", status=0, statusText="", ok=false
  JS_SetPropertyStr(ctx, result, "type", JS_NewString(ctx, "error"));
  JS_SetPropertyStr(ctx, result, "status", JS_NewInt32(ctx, 0));
  JS_SetPropertyStr(ctx, result, "statusText", JS_NewString(ctx, ""));
  JS_SetPropertyStr(ctx, result, "ok", JS_FALSE);
  return result;
}

// Response.json(body, init) — static method, creates a JSON response
static JSValue response_json_static(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue body = (argc >= 1) ? argv[0] : JS_UNDEFINED;

  // 用引擎原生 JSON.stringify（Node 内部行为，不受全局 JSON 篡改影响），
  // 省去全局对象与 JSON.stringify 的两次属性查找 + JS_Call。
  JSValue json_str = JS_JSONStringify(ctx, body, JS_UNDEFINED, JS_UNDEFINED);

  if (JS_IsException(json_str))
    return json_str;

  // Build init with Content-Type: application/json
  JSValue init = JS_NewObject(ctx);
  JSValue headers = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, headers, "content-type", JS_NewString(ctx, "application/json"));
  JS_SetPropertyStr(ctx, init, "headers", headers);

  if (argc >= 2 && JS_IsObject(argv[1])) {
    JSValue opt;
    opt = JS_GetPropertyStr(ctx, argv[1], "status");
    if (!JS_IsUndefined(opt)) {
      JS_SetPropertyStr(ctx, init, "status", opt);  // takes ownership
    } else {
      JS_FreeValue(ctx, opt);
    }
    opt = JS_GetPropertyStr(ctx, argv[1], "statusText");
    if (!JS_IsUndefined(opt)) {
      JS_SetPropertyStr(ctx, init, "statusText", opt);  // takes ownership
    } else {
      JS_FreeValue(ctx, opt);
    }
  }

  // new Response(json_str, init)
  JSValue args[2] = {json_str, init};
  JSValue result = JS_CallConstructor(ctx, this_val, 2, args);

  JS_FreeValue(ctx, init);
  JS_FreeValue(ctx, json_str);
  return result;
}

static JSValue headers_constructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  if (JS_IsUndefined(new_target)) {
    // Called as function, not constructor
    return JS_ThrowTypeError(ctx, "Headers constructor must be called with 'new'");
  }

  JSValue init = (argc > 0) ? argv[0] : JS_UNDEFINED;
  return headers_create(ctx, init);
}

// Abort event handler — invoked when the AbortSignal's 'abort' event fires.
// Receives the fetch_ctx pointer encoded as an int64 in func_data[0].
// Rejects the fetch promise with an AbortError and closes the TCP connection.
static JSValue fetch_abort_handler(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv,
                                   int magic, JSValueConst* func_data) {
  int64_t handle_val = 0;
  if (JS_ToInt64(ctx, &handle_val, func_data[0]) != 0)
    return JS_UNDEFINED;
  /* Resolve through the handle table: a stale listener fires with a handle
   * whose slot has been cleared on ctx free -> NULL, no dangling pointer. */
  jsrt_fetch_context_t* fetch_ctx = fetch_abort_lookup((int)handle_val);
  // Use atomic load for aborted/freed/closing since aborted may be written
  // by the HTTPS worker thread. freed/closing are main-thread-only but we
  // load them atomically alongside aborted for consistency.
  if (!fetch_ctx || __atomic_load_n(&fetch_ctx->aborted, __ATOMIC_ACQUIRE) ||
      fetch_ctx->freed || fetch_ctx->closing)
    return JS_UNDEFINED;
  __atomic_store_n(&fetch_ctx->aborted, 1, __ATOMIC_RELEASE);

  JSContext* jctx = (fetch_ctx->rt && fetch_ctx->rt->ctx) ? fetch_ctx->rt->ctx : ctx;

  // Reject the promise with an AbortError (if not already settled).
  // fetch_settle_reject is idempotent: it clears both callbacks before
  // invoking them and is a no-op if the promise already settled via an
  // async I/O callback. This closes the double-free window that Scudo/MTE
  // reported as "Pointer tag ... was truncated" + SIGABRT.
  if (!JS_IsUndefined(fetch_ctx->reject_func) && !fetch_ctx->settled) {
    JSValue error = fetch_make_abort_error(jctx, fetch_ctx->abort_signal);
    fetch_settle_reject(fetch_ctx, error);
  }

  // Cancel the in-flight request by safely closing the TCP connection.
  // fetch_context_safe_close checks tcp_initialized, closing, and work_started
  // flags to prevent double-close and use-after-free. If HTTPS work is in
  // progress (uv_queue_work dispatched), it sets aborted + uv_cancel instead
  // of closing the handle, letting https_done_cb handle cleanup.
  fetch_context_safe_close(fetch_ctx);
  return JS_UNDEFINED;
}

// Internal fetch starter shared by jsrt_fetch and the redirect follower.
//
// Takes ownership of:
//   - resolve_func / reject_func (one reference each; freed on completion)
//   - body (malloc'd buffer, may be NULL)
//   - headers (linked list, may be NULL)
// method and url are duplicated internally (caller keeps ownership).
// `signal` is a borrowed reference to an AbortSignal (or null/undefined);
// fetch_start_internal dups it if it needs to keep it.
static void fetch_start_internal(JSContext* ctx, const char* url, const char* method, const char* body,
                                 size_t body_len, jsrt_header_entry_t* headers, JSValue resolve_func,
                                 JSValue reject_func, int redirect_count, JSValueConst signal) {
  jsrt_fetch_context_t* fetch_ctx = malloc(sizeof(jsrt_fetch_context_t));
  if (!fetch_ctx) {
    JSValue error = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, error, "message", JS_NewString(ctx, "Out of memory"));
    JS_Call(ctx, reject_func, JS_UNDEFINED, 1, &error);
    JS_FreeValue(ctx, error);
    JS_FreeValue(ctx, resolve_func);
    JS_FreeValue(ctx, reject_func);
    if (body)
      free((void*)body);
    if (headers)
      free_header_list(headers);
    return;
  }

  memset(fetch_ctx, 0, sizeof(jsrt_fetch_context_t));
  fetch_ctx->rt = JS_GetContextOpaque(ctx);
  fetch_ctx->resolve_func = resolve_func;
  fetch_ctx->reject_func = reject_func;
  fetch_ctx->method = strdup(method ? method : "GET");
  fetch_ctx->body = (char*)body;
  fetch_ctx->body_len = body_len;
  fetch_ctx->headers = headers;
  fetch_ctx->url = strdup(url);
  fetch_ctx->redirect_count = redirect_count;
  fetch_ctx->abort_signal = JS_UNDEFINED;
  fetch_ctx->abort_handler = JS_UNDEFINED;
  fetch_ctx->abort_listener_added = 0;
  fetch_ctx->aborted = 0;

  // AbortSignal support: if a signal is provided, check whether it has already
  // been aborted (reject immediately) or register an 'abort' listener so the
  // in-flight request can be cancelled.
  if (!JS_IsUndefined(signal) && !JS_IsNull(signal) && JS_IsObject(signal)) {
    // Check signal.aborted
    JSValue aborted_val = JS_GetPropertyStr(ctx, signal, "aborted");
    int already_aborted = JS_ToBool(ctx, aborted_val);
    JS_FreeValue(ctx, aborted_val);

    if (already_aborted) {
      // Signal already aborted — reject immediately with the standard reason.
      JSValue error = fetch_make_abort_error(ctx, signal);
      fetch_settle_reject(fetch_ctx, error);
      fetch_context_safe_close(fetch_ctx);
      return;
    }

    // Keep a reference to the signal.
    fetch_ctx->abort_signal = JS_DupValue(ctx, signal);

    // Register an indirect handle (never expose the raw ctx pointer to JS).
    if (fetch_abort_register(fetch_ctx) < 0) {
      // Handle table full: skip listener registration; request still works,
      // it just cannot be aborted via the signal.
      JS_FreeValue(ctx, fetch_ctx->abort_signal);
      fetch_ctx->abort_signal = JS_UNDEFINED;
    }

    // Create the abort handler as a C function carrying the opaque handle.
    JSValue ptr_val = JS_NewInt64(ctx, (int64_t)fetch_ctx->abort_handle);
    fetch_ctx->abort_handler = JS_NewCFunctionData(ctx, fetch_abort_handler, 0, 0, 1, &ptr_val);
    JS_FreeValue(ctx, ptr_val);

    if (!JS_IsException(fetch_ctx->abort_handler)) {
      // Register the listener: signal.addEventListener('abort', handler)
      JSValue add_fn = JS_GetPropertyStr(ctx, fetch_ctx->abort_signal, "addEventListener");
      if (JS_IsFunction(ctx, add_fn)) {
        JSValue args[2] = {JS_NewString(ctx, "abort"), fetch_ctx->abort_handler};
        JSValue call_result = JS_Call(ctx, add_fn, fetch_ctx->abort_signal, 2, args);
        if (!JS_IsException(call_result)) {
          fetch_ctx->abort_listener_added = 1;
        }
        JS_FreeValue(ctx, call_result);
        JS_FreeValue(ctx, args[0]);
      }
      JS_FreeValue(ctx, add_fn);
    }
  }

  if (parse_url(url, &fetch_ctx->host, &fetch_ctx->port, &fetch_ctx->path, &fetch_ctx->is_https) != 0) {
    JSValue error = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, error, "message", JS_NewString(ctx, "Invalid URL"));
    fetch_settle_reject(fetch_ctx, error);
    fetch_context_safe_close(fetch_ctx);
    return;
  }

  // Check for HTTP proxy support
  // For HTTP URLs: connect to proxy, send full URL as request path
  // For HTTPS URLs: connect to proxy, send CONNECT to establish tunnel,
  //   then do SSL handshake over the tunnel
  {
    char* proxy_url = get_proxy_for_url(fetch_ctx->is_https, fetch_ctx->host);
    if (proxy_url) {
      char* proxy_host = NULL;
      int proxy_port = 0;
      if (parse_proxy_url(proxy_url, &proxy_host, &proxy_port) == 0 && proxy_host) {
        fetch_ctx->use_proxy = 1;
        fetch_ctx->connect_host = proxy_host;
        fetch_ctx->connect_port = proxy_port;

        if (!fetch_ctx->is_https) {
          // HTTP proxy: rebuild path as full URL
          char new_path[4096];
          if (fetch_ctx->port == 80) {
            snprintf(new_path, sizeof(new_path), "http://%s%s", fetch_ctx->host, fetch_ctx->path);
          } else {
            snprintf(new_path, sizeof(new_path), "http://%s:%d%s", fetch_ctx->host, fetch_ctx->port, fetch_ctx->path);
          }
          free(fetch_ctx->path);
          fetch_ctx->path = strdup(new_path);
        }
        // For HTTPS: path stays as-is; CONNECT tunnel is handled in on_connect
      } else {
        free(proxy_host);
      }
      free(proxy_url);
    }
  }

  // If not using proxy, connect directly to the target host
  if (!fetch_ctx->use_proxy) {
    fetch_ctx->connect_host = strdup(fetch_ctx->host);
    fetch_ctx->connect_port = fetch_ctx->port;
  }

  // Check for HTTPS support if needed
  if (fetch_ctx->is_https && !openssl_handle) {
    JSValue error = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, error, "message",
                      JS_NewString(ctx,
                                   "HTTPS not supported: OpenSSL library not found. "
                                   "Please install OpenSSL to use HTTPS URLs. "
                                   "当前不支持 HTTPS：未找到 OpenSSL 库。请安装 OpenSSL 以使用 HTTPS URL。"));
    fetch_settle_reject(fetch_ctx, error);
    fetch_context_safe_close(fetch_ctx);
    return;
  }

  fetch_ctx->parser = jsrt_http_parser_create(ctx, JSRT_HTTP_RESPONSE);
  if (!fetch_ctx->parser) {
    JSValue error = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, error, "message", JS_NewString(ctx, "Failed to create HTTP parser"));
    fetch_settle_reject(fetch_ctx, error);
    fetch_context_safe_close(fetch_ctx);
    return;
  }

  fetch_ctx->dns_req.data = fetch_ctx;

  struct addrinfo hints;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;

  char port_str[16];
  snprintf(port_str, sizeof(port_str), "%d", fetch_ctx->connect_port);

  /* Cache hit: connect directly, skipping the resolver round-trip. */
  {
    JSRT_DnsCache* dns_cache = jsrt_dns_cache_for_runtime(fetch_ctx->rt);
    struct sockaddr_storage cached_addr;
    int cached_family = 0;
    if (dns_cache && jsrt_dns_cache_lookup(dns_cache, fetch_ctx->connect_host, &cached_addr, &cached_family) &&
        (cached_family == AF_INET || cached_family == AF_INET6)) {
      if (cached_family == AF_INET) {
        ((struct sockaddr_in*)&cached_addr)->sin_port = htons(fetch_ctx->connect_port);
      } else {
        ((struct sockaddr_in6*)&cached_addr)->sin6_port = htons(fetch_ctx->connect_port);
      }
      JSRT_Debug("fetch: DNS cache hit for %s", fetch_ctx->connect_host);
      int cret = uv_tcp_init(fetch_ctx->rt->uv_loop, &fetch_ctx->tcp_handle);
      if (cret == 0) {
        fetch_ctx->tcp_initialized = 1;
        fetch_ctx->tcp_handle.data = fetch_ctx;
        fetch_ctx->connect_req.data = fetch_ctx;
        cret = uv_tcp_connect(&fetch_ctx->connect_req, &fetch_ctx->tcp_handle, (const struct sockaddr*)&cached_addr,
                              on_connect);
        if (cret == 0) {
          return;  /* connection in flight; no DNS request started */
        }
        char error_msg[256];
        snprintf(error_msg, sizeof(error_msg), "TCP connect failed: %s", uv_strerror(cret));
        JSValue error = fetch_make_network_error(ctx, error_msg, uv_err_name(cret));
        fetch_settle_reject(fetch_ctx, error);
        fetch_context_safe_close(fetch_ctx);
        return;
      }
      /* uv_tcp_init failed: fall through to the DNS path which reports the
       * same class of error consistently. */
    }
  }

  fetch_ctx->dns_pending = 1;  /* UAF fix: mark DNS in flight */
  int ret = uv_getaddrinfo(fetch_ctx->rt->uv_loop, &fetch_ctx->dns_req, on_resolve, fetch_ctx->connect_host, port_str, &hints);
  if (ret != 0) {
    fetch_ctx->dns_pending = 0;  /* uv_getaddrinfo failed synchronously; no callback will fire */
    char error_msg[256];
    snprintf(error_msg, sizeof(error_msg), "DNS resolution start failed: %s", uv_strerror(ret));
    JSValue error = fetch_make_network_error(ctx, error_msg, uv_err_name(ret));
    fetch_settle_reject(fetch_ctx, error);
    fetch_context_safe_close(fetch_ctx);
  }
}

// Check whether the completed response in `ctx` is a 3xx redirect that should
// be followed. If so, steals the promise (resolve/reject), headers and (maybe)
// body from `ctx`, starts a new fetch towards the Location URL, and returns 1.
// Returns 0 when no redirect is followed (caller resolves the promise normally).
//
// When this returns 1, the caller MUST NOT touch ctx->resolve_func,
// ctx->reject_func, ctx->headers or ctx->body (they have been transferred to
// the new fetch). The caller should still close the current TCP connection.
static int fetch_maybe_redirect(jsrt_fetch_context_t* ctx) {
  if (!ctx || !ctx->rt || !ctx->rt->ctx)
    return 0;
  if (!ctx->parser || !ctx->parser->current_message)
    return 0;

  jsrt_http_message_t* msg = ctx->parser->current_message;
  int status = msg->status_code;
  if (status < 300 || status >= 400)
    return 0;
  if (status == 304)
    return 0;
  // Only follow 301, 302, 303, 307, 308
  if (status != 301 && status != 302 && status != 303 && status != 307 && status != 308)
    return 0;
  // Prevent infinite redirect loops
  if (ctx->redirect_count >= 20)
    return 0;

  const char* location = jsrt_http_headers_get(&msg->headers, "location");
  if (!location || !*location)
    return 0;

  char* new_url = resolve_redirect_url(location, ctx->url);
  if (!new_url)
    return 0;

  // Determine the new method and whether to drop the request body.
  // 303 -> always GET, drop body.
  // 301/302 with POST -> GET, drop body (matches browser behavior).
  // 307/308 -> preserve method and body.
  const char* new_method = ctx->method;
  int drop_body = 0;
  if (status == 303) {
    new_method = "GET";
    drop_body = 1;
  } else if ((status == 301 || status == 302) && ctx->method && strcasecmp(ctx->method, "POST") == 0) {
    new_method = "GET";
    drop_body = 1;
  }

  // Steal the promise callbacks so the new fetch resolves the same promise.
  JSValue resolve_func = ctx->resolve_func;
  JSValue reject_func = ctx->reject_func;
  ctx->resolve_func = JS_UNDEFINED;
  ctx->reject_func = JS_UNDEFINED;

  // Steal the headers list.
  jsrt_header_entry_t* headers = ctx->headers;
  ctx->headers = NULL;

  // Steal the body (unless it must be dropped).
  char* body = NULL;
  size_t body_len = 0;
  if (!drop_body && ctx->body) {
    body = ctx->body;
    body_len = ctx->body_len;
    ctx->body = NULL;
    ctx->body_len = 0;
  }

  // When the body is dropped, also strip body-related headers.
  if (drop_body && headers) {
    headers_remove_by_name(&headers, "Content-Length");
    headers_remove_by_name(&headers, "Content-Type");
  }

  int redirect_count = ctx->redirect_count + 1;
  JSContext* jctx = ctx->rt->ctx;

  JSRT_Debug("JSRT_Fetch: following %d redirect -> %s (method=%s, count=%d)", status, new_url, new_method,
             redirect_count);

  // Start a new fetch reusing the same promise. fetch_start_internal takes
  // ownership of resolve_func, reject_func, body and headers.
  // Pass the abort signal through so redirects can still be cancelled.
  fetch_start_internal(jctx, new_url, new_method, body, body_len, headers, resolve_func, reject_func,
                       redirect_count, ctx->abort_signal);

  free(new_url);
  return 1;
}

JSValue jsrt_fetch(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "fetch requires at least 1 argument");
  }

  // Accept a URL string, a WHATWG URL object, or a Request object as the
  // first argument. A URL has an `href` string property; a Request has a
  // `url` string property. Objects with neither (e.g. plain objects) are
  // rejected instead of silently stringified into "[object Object]".
  const char* url = NULL;
  if (JS_IsObject(argv[0]) && !JS_IsArray(ctx, argv[0])) {
    JSValue href_val = JS_GetPropertyStr(ctx, argv[0], "href");
    if (JS_IsString(href_val)) {
      url = JS_ToCString(ctx, href_val);
    }
    JS_FreeValue(ctx, href_val);
    if (!url) {
      // Request object — extract its url property.
      JSValue url_val = JS_GetPropertyStr(ctx, argv[0], "url");
      if (JS_IsString(url_val)) {
        url = JS_ToCString(ctx, url_val);
      }
      JS_FreeValue(ctx, url_val);
    }
    if (!url) {
      return JS_ThrowTypeError(ctx, "fetch: first argument is not a valid URL or Request");
    }
  } else {
    url = JS_ToCString(ctx, argv[0]);
  }
  if (!url) {
    return JS_EXCEPTION;
  }

  JSValue resolving_funcs[2];
  JSValue promise = JS_NewPromiseCapability(ctx, resolving_funcs);
  if (JS_IsException(promise)) {
    JS_FreeCString(ctx, url);
    return JS_EXCEPTION;
  }

  // The promise callbacks are duplicated here; fetch_start_internal takes
  // ownership of these references (it frees them when the fetch completes).
  JSValue resolve_func = JS_DupValue(ctx, resolving_funcs[0]);
  JSValue reject_func = JS_DupValue(ctx, resolving_funcs[1]);

  // Defaults
  const char* method = "GET";
  char* method_alloc = NULL;
  char* body = NULL;
  size_t body_len = 0;
  jsrt_header_entry_t* headers = NULL;

  // When the first argument is a Request object, inherit its method, body and
  // headers (options may still override these below).
  int first_arg_is_request = (JS_IsObject(argv[0]) && !JS_IsArray(ctx, argv[0]));
  if (first_arg_is_request) {
    JSValue req_method = JS_GetPropertyStr(ctx, argv[0], "method");
    if (JS_IsString(req_method)) {
      const char* method_str = JS_ToCString(ctx, req_method);
      if (method_str) {
        method_alloc = strdup(method_str);
        if (method_alloc)
          method = method_alloc;
        JS_FreeCString(ctx, method_str);
      }
    }
    JS_FreeValue(ctx, req_method);

    // Body: extract bytes from the Request's _body_buffer (ArrayBuffer).
    JSValue body_buf = JS_GetPropertyStr(ctx, argv[0], "_body_buffer");
    if (!JS_IsException(body_buf) && !JS_IsUndefined(body_buf) && !JS_IsNull(body_buf)) {
      size_t ab_size = 0;
      uint8_t* ab_data = JS_GetArrayBuffer(ctx, &ab_size, body_buf);
      if (ab_data && ab_size > 0) {
        body = malloc(ab_size);
        if (body) {
          memcpy(body, ab_data, ab_size);
          body_len = ab_size;
        }
      }
    }
    JS_FreeValue(ctx, body_buf);

    // Headers: copy from the Request's headers object.
    JSValue req_headers = JS_GetPropertyStr(ctx, argv[0], "headers");
    if (JS_IsObject(req_headers)) {
      JSPropertyEnum* tab;
      uint32_t len;
      if (JS_GetOwnPropertyNames(ctx, &tab, &len, req_headers, JS_GPN_STRING_MASK) == 0) {
        jsrt_header_entry_t** current_header = &headers;
        for (uint32_t i = 0; i < len; i++) {
          JSValue key = JS_AtomToString(ctx, tab[i].atom);
          JSValue value = JS_GetProperty(ctx, req_headers, tab[i].atom);
          const char* key_str = JS_ToCString(ctx, key);
          const char* value_str = JS_ToCString(ctx, value);
          if (key_str && value_str && !JS_IsFunction(ctx, value)) {
            jsrt_header_entry_t* entry = malloc(sizeof(jsrt_header_entry_t));
            if (entry) {
              entry->name = strdup(key_str);
              entry->value = strdup(value_str);
              entry->next = NULL;
              *current_header = entry;
              current_header = &entry->next;
            }
          }
          if (key_str)
            JS_FreeCString(ctx, key_str);
          if (value_str)
            JS_FreeCString(ctx, value_str);
          JS_FreeValue(ctx, key);
          JS_FreeValue(ctx, value);
          JS_FreeAtom(ctx, tab[i].atom);
        }
        js_free(ctx, tab);
      }
    }
    JS_FreeValue(ctx, req_headers);
  }

  if (argc >= 2 && JS_IsObject(argv[1])) {
    JSValue method_val = JS_GetPropertyStr(ctx, argv[1], "method");
    if (JS_IsString(method_val)) {
      const char* method_str = JS_ToCString(ctx, method_val);
      if (method_str) {
        if (method_alloc)
          free(method_alloc);
        method_alloc = strdup(method_str);
        if (method_alloc)
          method = method_alloc;
        JS_FreeCString(ctx, method_str);
      }
    }
    JS_FreeValue(ctx, method_val);

    JSValue body_val = JS_GetPropertyStr(ctx, argv[1], "body");
    if (!JS_IsUndefined(body_val) && !JS_IsNull(body_val)) {
      // Free any inherited body before replacing it.
      if (body) {
        free(body);
        body = NULL;
        body_len = 0;
      }

      // Check for Blob-like object with _buffer property first (Blob/File in
      // jsrt store their data on _buffer as an ArrayBuffer). We must check
      // this BEFORE jsrt_to_bytes, otherwise the helper's JS_ToString fallback
      // would stringify the Blob to "[object Object]".
      JSValue inner = JS_GetPropertyStr(ctx, body_val, "_buffer");
      size_t ab_size = 0;
      uint8_t* ab_data = NULL;
      if (!JS_IsException(inner) && !JS_IsUndefined(inner) && !JS_IsNull(inner)) {
        ab_data = JS_GetArrayBuffer(ctx, &ab_size, inner);
      }
      JS_FreeValue(ctx, inner);

      if (ab_data && ab_size > 0) {
        body = malloc(ab_size);
        if (body) {
          memcpy(body, ab_data, ab_size);
          body_len = ab_size;
        }
      } else {
        // Use the unified helper to handle String/TypedArray/DataView/
        // ArrayBuffer/fallback uniformly. This fixes the previous fallthrough
        // bug where a TypedArray would slip through JS_GetArrayBuffer (which
        // returns NULL for typed arrays) into the wrong JS_ToString path
        // (yielding e.g. "1,2,3" for a Uint8Array).
        jsrt_bytes_t bytes;
        if (jsrt_to_bytes(ctx, &bytes, body_val) == 0 && bytes.start != NULL) {
          body = malloc(bytes.length + 1);
          if (body) {
            memcpy(body, bytes.start, bytes.length);
            body[bytes.length] = '\0';
            body_len = bytes.length;
          } else {
            body_len = 0;
          }
        }
        jsrt_bytes_free(ctx, &bytes);
      }
    }
    JS_FreeValue(ctx, body_val);

    // Parse headers (replace any inherited headers).
    JSValue headers_val = JS_GetPropertyStr(ctx, argv[1], "headers");
    if (JS_IsObject(headers_val)) {
      // Free inherited headers.
      if (headers) {
        free_header_list(headers);
        headers = NULL;
      }
      JSPropertyEnum* tab;
      uint32_t len;
      if (JS_GetOwnPropertyNames(ctx, &tab, &len, headers_val, JS_GPN_STRING_MASK) == 0) {
        jsrt_header_entry_t** current_header = &headers;

        for (uint32_t i = 0; i < len; i++) {
          JSValue key = JS_AtomToString(ctx, tab[i].atom);
          JSValue value = JS_GetProperty(ctx, headers_val, tab[i].atom);

          const char* key_str = JS_ToCString(ctx, key);
          const char* value_str = JS_ToCString(ctx, value);

          if (key_str && value_str) {
            jsrt_header_entry_t* entry = malloc(sizeof(jsrt_header_entry_t));
            if (entry) {
              entry->name = strdup(key_str);
              entry->value = strdup(value_str);
              entry->next = NULL;
              *current_header = entry;
              current_header = &entry->next;
            }
          }

          if (key_str)
            JS_FreeCString(ctx, key_str);
          if (value_str)
            JS_FreeCString(ctx, value_str);

          JS_FreeValue(ctx, key);
          JS_FreeValue(ctx, value);
          JS_FreeAtom(ctx, tab[i].atom);
        }
        js_free(ctx, tab);
      }
    }
    JS_FreeValue(ctx, headers_val);
  }

  // Extract AbortSignal from options (WHATWG Fetch: options.signal).
  // Also supports passing a Request as the first argument, in which case the
  // Request's signal is inherited unless the options override it.
  JSValue signal_val = JS_UNDEFINED;
  if (argc >= 1 && JS_IsObject(argv[0]) && !JS_IsArray(ctx, argv[0])) {
    // First arg may be a Request object — inherit its signal.
    JSValue req_signal = JS_GetPropertyStr(ctx, argv[0], "signal");
    if (!JS_IsUndefined(req_signal) && !JS_IsNull(req_signal)) {
      signal_val = req_signal;
    } else {
      JS_FreeValue(ctx, req_signal);
    }
  }
  if (argc >= 2 && JS_IsObject(argv[1])) {
    JSValue opt_signal = JS_GetPropertyStr(ctx, argv[1], "signal");
    if (!JS_IsUndefined(opt_signal) && !JS_IsNull(opt_signal)) {
      // Options signal overrides any inherited signal.
      if (!JS_IsUndefined(signal_val)) {
        JS_FreeValue(ctx, signal_val);
      }
      signal_val = opt_signal;
    } else {
      JS_FreeValue(ctx, opt_signal);
    }
  }

  // fetch_start_internal takes ownership of resolve_func, reject_func, body
  // and headers. method and url are duplicated internally. signal is borrowed.
  fetch_start_internal(ctx, url, method, body, body_len, headers, resolve_func, reject_func, 0, signal_val);

  if (method_alloc)
    free(method_alloc);

  if (!JS_IsUndefined(signal_val)) {
    JS_FreeValue(ctx, signal_val);
  }
  JS_FreeValue(ctx, resolving_funcs[0]);
  JS_FreeValue(ctx, resolving_funcs[1]);
  JS_FreeCString(ctx, url);
  return promise;
}

void JSRT_RuntimeSetupHttpFetch(JSRT_Runtime* rt) {
  JS_SetPropertyStr(rt->ctx, rt->global, "fetch", JS_NewCFunction(rt->ctx, jsrt_fetch, "fetch", 1));
  JSValue headers_ctor = JS_NewCFunction2(rt->ctx, headers_constructor, "Headers", 1, JS_CFUNC_constructor, 0);
  JSValue headers_proto = JS_NewObject(rt->ctx);
  JS_SetPropertyStr(rt->ctx, headers_proto, "get", JS_NewCFunction(rt->ctx, headers_get, "get", 1));
  JS_SetPropertyStr(rt->ctx, headers_proto, "set", JS_NewCFunction(rt->ctx, headers_set, "set", 2));
  JS_SetPropertyStr(rt->ctx, headers_proto, "append", JS_NewCFunction(rt->ctx, headers_append, "append", 2));
  JS_SetPropertyStr(rt->ctx, headers_proto, "has", JS_NewCFunction(rt->ctx, headers_has, "has", 1));
  JS_SetPropertyStr(rt->ctx, headers_proto, "delete", JS_NewCFunction(rt->ctx, headers_delete, "delete", 1));
  JS_SetPropertyStr(rt->ctx, headers_proto, "entries", JS_NewCFunction(rt->ctx, headers_entries, "entries", 0));
  JS_SetPropertyStr(rt->ctx, headers_proto, "keys", JS_NewCFunction(rt->ctx, headers_keys, "keys", 0));
  JS_SetPropertyStr(rt->ctx, headers_proto, "values", JS_NewCFunction(rt->ctx, headers_values, "values", 0));
  JS_SetPropertyStr(rt->ctx, headers_proto, "forEach", JS_NewCFunction(rt->ctx, headers_for_each, "forEach", 1));

  JSValue global = JS_GetGlobalObject(rt->ctx);
  JSValue symbol_obj = JS_GetPropertyStr(rt->ctx, global, "Symbol");
  JSValue iterator_symbol = JS_GetPropertyStr(rt->ctx, symbol_obj, "iterator");
  JS_FreeValue(rt->ctx, symbol_obj);
  JS_FreeValue(rt->ctx, global);

  if (!JS_IsUndefined(iterator_symbol)) {
    JSAtom iterator_atom = JS_ValueToAtom(rt->ctx, iterator_symbol);
    if (iterator_atom != JS_ATOM_NULL) {
      JS_SetProperty(rt->ctx, headers_proto, iterator_atom,
                     JS_NewCFunction(rt->ctx, headers_symbol_iterator, "[Symbol.iterator]", 0));
      JS_FreeAtom(rt->ctx, iterator_atom);
    }
  }
  JS_FreeValue(rt->ctx, iterator_symbol);

  JS_SetPropertyStr(rt->ctx, headers_ctor, "prototype", headers_proto);
  JS_SetPropertyStr(rt->ctx, rt->global, "Headers", headers_ctor);
  JS_SetPropertyStr(rt->ctx, rt->global, "Request",
                    JS_NewCFunction2(rt->ctx, request_constructor, "Request", 2, JS_CFUNC_constructor, 0));

  JSValue response_ctor =
      JS_NewCFunction2(rt->ctx, response_constructor, "Response", 2, JS_CFUNC_constructor, 0);
  // Response static methods (WHATWG Fetch standard)
  JS_SetPropertyStr(rt->ctx, response_ctor, "redirect",
                    JS_NewCFunction(rt->ctx, response_redirect_static, "redirect", 2));
  JS_SetPropertyStr(rt->ctx, response_ctor, "error",
                    JS_NewCFunction(rt->ctx, response_error_static, "error", 0));
  JS_SetPropertyStr(rt->ctx, response_ctor, "json",
                    JS_NewCFunction(rt->ctx, response_json_static, "json", 2));
  JS_SetPropertyStr(rt->ctx, rt->global, "Response", response_ctor);
  JSRT_Debug("HTTP Fetch with llhttp setup completed");
}
