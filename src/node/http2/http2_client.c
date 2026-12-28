/*
 * http2_client.c - Node-compatible http2.connect() with real multiplexing
 * via libnghttp2 over a libuv TCP connection (h2c prior-knowledge).
 *
 * The nghttp2 session handles framing/HPACK/multiplexing; libuv moves bytes.
 * Multiple request() calls create concurrent streams on one connection.
 */

#include <stdlib.h>
#include <string.h>
#include <uv.h>
#include <nghttp2/nghttp2.h>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/socket.h>
#include <netdb.h>
#include <unistd.h>
#else
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include <quickjs.h>
#include "../../runtime.h"
#include "../../util/debug.h"
#include "../../util/ssl_client.h"
#include "../dns/dns_fallback.h"
#include "../../http/parser.h"
#include "http2_internal.h"

/* hidden-property pointer helpers (BigInt64 holds the pointer value exactly;
 * JS_NewInt64 degrades to double and corrupts Android heap addresses ~2^62) */
static uintptr_t ptr_get(JSContext* ctx, JSValue obj, const char* key) {
  JSValue v = JS_GetPropertyStr(ctx, obj, key);
  uintptr_t p = 0;
  if (!JS_IsUndefined(v)) {
    int64_t i = 0;
    JS_ToInt64Ext(ctx, &i, v);
    p = (uintptr_t)i;
  }
  JS_FreeValue(ctx, v);
  return p;
}
static void ptr_set(JSContext* ctx, JSValue obj, const char* key, uintptr_t p) {
  JS_SetPropertyStr(ctx, obj, key, jsrt_ptr_to_js(ctx, (void*)p));
}
static uint32_t arr_len(JSContext* ctx, JSValue arr) {
  JSValue v = JS_GetPropertyStr(ctx, arr, "length");
  uint32_t n = 0; JS_ToUint32(ctx, &n, v); JS_FreeValue(ctx, v); return n;
}
static void emit(JSContext* ctx, JSValue obj, const char* name, int argc, JSValueConst* argv) {
  JSValue listeners = JS_GetPropertyStr(ctx, obj, "_listeners");
  JSValue arr = JS_GetPropertyStr(ctx, listeners, name);
  if (JS_IsArray(ctx, arr)) {
    uint32_t n = arr_len(ctx, arr);
    for (uint32_t i = 0; i < n; i++) {
      JSValue fn = JS_GetPropertyUint32(ctx, arr, i);
      if (JS_IsFunction(ctx, fn)) {
        JSValue r = JS_Call(ctx, fn, obj, argc, argv);
        JS_FreeValue(ctx, r);
      }
      JS_FreeValue(ctx, fn);
    }
  }
  JS_FreeValue(ctx, arr); JS_FreeValue(ctx, listeners);
}

/* Wrap raw bytes in a Uint8Array view. H2 'data' chunks must arrive as typed
 * views: Node consumers (axios http2 adapter, stream pipelines) read
 * .length / Buffer.concat on them; a bare ArrayBuffer breaks those. */
static JSValue h2_chunk_buffer(JSContext* ctx, const uint8_t* data, size_t len) {
  JSValue ab = JS_NewArrayBufferCopy(ctx, data, len);
  if (JS_IsException(ab)) return ab;
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue u8_ctor = JS_GetPropertyStr(ctx, global, "Uint8Array");
  JSValue view = JS_UNDEFINED;
  if (JS_IsFunction(ctx, u8_ctor)) {
    JSValue args[1] = {ab};
    view = JS_CallConstructor(ctx, u8_ctor, 1, args);
  }
  JS_FreeValue(ctx, u8_ctor);
  JS_FreeValue(ctx, global);
  JS_FreeValue(ctx, ab);
  return view;
}

typedef struct H2Stream {
  int32_t id;
  JSContext* ctx;
  JSValue obj;
  struct H2Session* sess;
  nghttp2_nv* nvs;
  size_t nv_count;
  struct H2Stream* next;
  /* Response body accumulation for Content-Encoding decompression. h2 data
   * arrives in frames; we buffer until stream close, then decompress once. */
  uint8_t* body_buf;
  size_t body_len;
  size_t body_cap;
  char* content_encoding;   /* strdup of Content-Encoding header, or NULL */
  bool headers_emitted;
} H2Stream;

typedef struct H2Session {
  JSContext* ctx;
  JSValue obj;
  uv_tcp_t tcp;
  bool destroyed;
  nghttp2_session* session;
  H2Stream* streams;

  /* TLS (h2 over HTTPS) state. The SSL object binds the socket fd directly
   * (fd-BIO). To avoid competing with libuv's stream reader, TLS mode uses a
   * uv_poll_t for readability notifications and reads exclusively via SSL_read;
   * uv_read_start is never called in TLS mode. */
  bool use_tls;
  char* hostname;
  jsrt_ssl_client_t* ssl;
  uv_poll_t poll;
  bool poll_active;
  uv_work_t handshake_req;
  bool handshake_queued;  /* handshake work in flight; obj is C-kept alive */
  JSValue obj_keep;       /* C-side strong ref to sess->obj during handshake */
  void* pending;          /* H2PendingReq list: requests queued pre-connect */
  bool tls_ready;
  int orig_fd_flags;      /* socket flags before we forced blocking for handshake */
  bool saved_flags_valid;
} H2Session;

static JSValue h2_session_on(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

/* Find a stream by id from the session (callbacks may pass session_user_data). */
static H2Stream* sess_find_stream(H2Session* sess, int32_t id) {
  if (!sess) return NULL;
  for (H2Stream* st = sess->streams; st; st = st->next)
    if (st->id == id) return st;
  return NULL;
}

/* write request with owned buffer */
typedef struct { uv_write_t req; char* buf; } H2Write;
static void h2_write_done(uv_write_t* r, int status) {
  (void)status;
  H2Write* w = (H2Write*)r;
  free(w->buf); free(w);
}

static ssize_t cb_send(nghttp2_session* s, const uint8_t* data, size_t len, int flags, void* ud) {
  (void)s; (void)flags;
  H2Session* sess = (H2Session*)ud;
  if (!sess || sess->destroyed) return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;

  /* TLS (memory BIOs): SSL_write produces ciphertext in the write BIO; drain
   * it and hand it to libuv (sole socket owner). */
  if (sess->use_tls && sess->tls_ready && sess->ssl) {
    int n = jsrt_ssl_client_write(sess->ssl, data, (int)len);
    if (n < 0) return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
    char* out = NULL;
    int out_len = 0;
    if (jsrt_ssl_client_take_output(sess->ssl, &out, &out_len) == 0 && out && out_len > 0) {
      H2Write* w = (H2Write*)malloc(sizeof(H2Write));
      if (!w) { free(out); return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE; }
      w->buf = out;  /* ownership moves to the write-done callback */
      uv_buf_t uvbuf = uv_buf_init(out, (unsigned int)out_len);
      int r = uv_write(&w->req, (uv_stream_t*)&sess->tcp, &uvbuf, 1, h2_write_done);
      if (r < 0) { free(out); free(w); return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE; }
    }
    return (ssize_t)len;
  }

  char* buf = (char*)malloc(len ? len : 1);
  if (!buf) return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
  memcpy(buf, data, len);
  H2Write* w = (H2Write*)malloc(sizeof(H2Write));
  if (!w) { free(buf); return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE; }
  w->buf = buf;
  uv_buf_t uvbuf = uv_buf_init(buf, (unsigned int)len);
  int r = uv_write(&w->req, (uv_stream_t*)&sess->tcp, &uvbuf, 1, h2_write_done);
  if (r < 0) { free(buf); free(w); return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE; }
  return (ssize_t)len;
}

static int cb_on_header(nghttp2_session* s, const nghttp2_frame* frame, const uint8_t* name,
                        size_t namelen, const uint8_t* value, size_t valuelen,
                        uint8_t flags, void* ud) {
  (void)s; (void)flags;
  H2Stream* st = sess_find_stream((H2Session*)ud, frame->hd.stream_id);
  if (!st) return 0;
  JSContext* ctx = st->ctx;
  JSValue hdrs = JS_GetPropertyStr(ctx, st->obj, "headers");
  char* kbuf = (char*)malloc(namelen + 1);
  if (kbuf) {
    memcpy(kbuf, name, namelen); kbuf[namelen] = 0;
    JS_SetPropertyStr(ctx, hdrs, kbuf, JS_NewStringLen(ctx, (const char*)value, valuelen));
    /* Capture Content-Encoding for body decompression. */
    if (strcasecmp(kbuf, "content-encoding") == 0) {
      if (st->content_encoding) free(st->content_encoding);
      st->content_encoding = (char*)malloc(valuelen + 1);
      if (st->content_encoding) {
        memcpy(st->content_encoding, value, valuelen);
        st->content_encoding[valuelen] = 0;
      }
    }
    free(kbuf);
  }
  JS_FreeValue(ctx, hdrs);
  return 0;
}

static int cb_on_data(nghttp2_session* s, uint8_t flags, int32_t stream_id,
                      const uint8_t* data, size_t len, void* ud) {
  (void)s; (void)flags;
  H2Stream* st = sess_find_stream((H2Session*)ud, stream_id);
  if (!st) return 0;

  /* When the body is compressed, buffer it: gzip/deflate/br need the whole
   * stream to decompress. Uncompressed bodies keep the original streaming
   * emit behavior. */
  if (st->content_encoding) {
    if (st->body_len + len > st->body_cap) {
      size_t need = st->body_len + len;
      size_t cap = st->body_cap ? st->body_cap : 4096;
      while (cap < need) cap *= 2;
      uint8_t* nb = (uint8_t*)realloc(st->body_buf, cap);
      if (!nb) return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
      st->body_buf = nb; st->body_cap = cap;
    }
    memcpy(st->body_buf + st->body_len, data, len);
    st->body_len += len;
    return 0;
  }

  JSValue buf = h2_chunk_buffer(st->ctx, data, len);
  emit(st->ctx, st->obj, "data", 1, &buf);
  JS_FreeValue(st->ctx, buf);
  return 0;
}

/* Fire the 'response' event when the response HEADERS frame completes
 * (Node semantics: ClientHttp2Stream emits 'response' with the header
 * object; :status is stored by cb_on_header as a pseudo-header).
 * GOAWAY frames are logged here too (this nghttp2 build has no dedicated
 * on_goaway callback). */
static int cb_on_frame_recv(nghttp2_session* s, const nghttp2_frame* frame, void* ud) {
  (void)s;
  H2Session* sess = (H2Session*)ud;
  if (!sess) return 0;
  if (frame->hd.type == NGHTTP2_GOAWAY) {
    return 0;
  }
  if (frame->hd.type != NGHTTP2_HEADERS) return 0;
  if (frame->headers.cat != NGHTTP2_HCAT_RESPONSE) return 0;
  H2Stream* st = sess_find_stream(sess, frame->hd.stream_id);
  if (!st || st->headers_emitted) return 0;
  st->headers_emitted = true;
  JSContext* ctx = st->ctx;
  JSValue hdrs = JS_GetPropertyStr(ctx, st->obj, "headers");
  /* Defensive: :status must exist for Node-compatible consumers. */
  JSValue status = JS_GetPropertyStr(ctx, hdrs, ":status");
  if (JS_IsUndefined(status)) {
    JS_SetPropertyStr(ctx, hdrs, ":status", JS_NewString(ctx, "200"));
  }
  JS_FreeValue(ctx, status);
  emit(ctx, st->obj, "response", 1, &hdrs);
  JS_FreeValue(ctx, hdrs);
  return 0;
}

static int cb_on_stream_close(nghttp2_session* s, int32_t id, uint32_t err, void* ud) {
  (void)s; (void)err;
  H2Session* sess = (H2Session*)ud;
  H2Stream** pp = &sess->streams;
  while (*pp) {
    if ((*pp)->id == id) {
      H2Stream* st = *pp; *pp = st->next;

      /* Decompress buffered body (gzip/deflate/br) and emit as one chunk. */
      if (st->content_encoding && st->body_buf && st->body_len > 0) {
        size_t out_len = 0;
        uint8_t* decoded = jsrt_http_decompress_body(st->body_buf, st->body_len,
                                                     st->content_encoding, &out_len);
        if (decoded) {
          JSValue buf = h2_chunk_buffer(st->ctx, decoded, out_len);
          emit(st->ctx, st->obj, "data", 1, &buf);
          JS_FreeValue(st->ctx, buf);
          free(decoded);
        } else {
          /* Decompression failed: emit raw bytes so data is not lost. */
          JSValue buf = h2_chunk_buffer(st->ctx, st->body_buf, st->body_len);
          emit(st->ctx, st->obj, "data", 1, &buf);
          JS_FreeValue(st->ctx, buf);
        }
      }

      emit(st->ctx, st->obj, "end", 0, NULL);
      if (st->body_buf) free(st->body_buf);
      if (st->content_encoding) free(st->content_encoding);
      if (st->nvs) {
        for (size_t i = 0; i < st->nv_count; i++) {
          free(st->nvs[i].name);
          free(st->nvs[i].value);
        }
        free(st->nvs);
      }
      JS_SetPropertyStr(st->ctx, st->obj, "_h2st", JS_UNDEFINED);  /* detach JS->C */
      JS_FreeValue(st->ctx, st->obj);  /* release the C-side duplicate ref */
      st->sess = NULL;
      free(st);
      return 0;
    }
    pp = &(*pp)->next;
  }
  return 0;
}

/* request body data provider: sends queued chunks then EOF */
static ssize_t cb_read_data(nghttp2_session* s, int32_t id, uint8_t* buf, size_t len,
                            uint32_t* flags, nghttp2_data_source* src, void* ud) {
  (void)s; (void)id; (void)ud;
  H2Stream* st = (H2Stream*)src->ptr;
  if (!st) { *flags |= NGHTTP2_DATA_FLAG_EOF; return 0; }
  JSContext* ctx = st->ctx;
  JSValue chunks = JS_GetPropertyStr(ctx, st->obj, "_chunks");
  JSValue arr = JS_GetPropertyStr(ctx, chunks, "data");
  uint32_t n = arr_len(ctx, arr);
  if (n == 0) {
    *flags |= NGHTTP2_DATA_FLAG_EOF;
    JS_FreeValue(ctx, arr); JS_FreeValue(ctx, chunks);
    return 0;
  }
  JSValue first = JS_GetPropertyUint32(ctx, arr, 0);
  size_t bytes = 0;
  const uint8_t* p = JS_GetArrayBuffer(ctx, &bytes, first);
  if (p) {
    size_t out = bytes < len ? bytes : len;
    memcpy(buf, p, out);
    JSValue splice = JS_GetPropertyStr(ctx, arr, "splice");
    JSValue a[2] = {JS_NewInt32(ctx, 0), JS_NewInt32(ctx, 1)};
    JSValue r = JS_Call(ctx, splice, arr, 2, a);
    JS_FreeValue(ctx, r); JS_FreeValue(ctx, a[0]); JS_FreeValue(ctx, a[1]); JS_FreeValue(ctx, splice);
    JS_FreeValue(ctx, first); JS_FreeValue(ctx, arr); JS_FreeValue(ctx, chunks);
    return (ssize_t)out;
  }
  /* string chunk */
  const char* cs = JS_ToCString(ctx, first);
  size_t out = 0;
  if (cs) { out = strlen(cs) < len ? strlen(cs) : len; memcpy(buf, cs, out); JS_FreeCString(ctx, cs);
    JSValue splice = JS_GetPropertyStr(ctx, arr, "splice");
    JSValue a[2] = {JS_NewInt32(ctx, 0), JS_NewInt32(ctx, 1)};
    JSValue r = JS_Call(ctx, splice, arr, 2, a);
    JS_FreeValue(ctx, r); JS_FreeValue(ctx, a[0]); JS_FreeValue(ctx, a[1]); JS_FreeValue(ctx, splice);
  }
  JS_FreeValue(ctx, first); JS_FreeValue(ctx, arr); JS_FreeValue(ctx, chunks);
  return (ssize_t)out;
}

static JSValue h2_stream_write(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  H2Stream* st = (H2Stream*)ptr_get(ctx, this_val, "_h2st");
  if (!st || argc < 1) return JS_UNDEFINED;
  JSValue chunks = JS_GetPropertyStr(ctx, this_val, "_chunks");
  JSValue arr = JS_GetPropertyStr(ctx, chunks, "data");
  JS_SetPropertyUint32(ctx, arr, arr_len(ctx, arr), JS_DupValue(ctx, argv[0]));
  JS_FreeValue(ctx, arr); JS_FreeValue(ctx, chunks);
  nghttp2_session_resume_data(st->sess->session, st->id);
  return JS_NewBool(ctx, true);
}
static JSValue h2_stream_end(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)argc; (void)argv; (void)ctx; (void)this_val;
  return JS_UNDEFINED;  /* data provider drains queued chunks and signals EOF */
}

/* Pending requests queued before the session is ready (Node allows request()
 * immediately after connect(); they are submitted once the nghttp2 session
 * exists). The queue holds the JS headers object; the stream is created in
 * h2_flush_pending when the session comes up (or dropped on error/close). */
typedef struct H2PendingReq {
  JSValue headers;
  struct H2PendingReq* next;
} H2PendingReq;

static void h2_flush_pending(H2Session* sess);

/* Create the JS-visible stream object (listeners/chunks/methods). When
 * `headers` is non-NULL the HTTP/2 request is submitted immediately;
 * otherwise the stream is created pending and submitted by h2_flush_pending
 * once the session is up (headers are taken from the pending queue then). */
static JSValue h2_create_stream_object(JSContext* ctx, H2Session* sess, JSValueConst headers_val);

/* HTTP/2 requires all four pseudo-headers on a request (:method/:path/
 * :scheme/:authority). Node fills in :scheme and :authority from the
 * session authority when the caller omits them; do the same, otherwise
 * servers reject the stream with PROTOCOL_ERROR (observed: GOAWAY err=1
 * right after our HEADERS from nghttp2.org). Shared by the direct-submit
 * and pending-queue flush paths. */
static void h2_ensure_pseudo_headers(H2Session* sess, H2Stream* st) {
  const char* defaults[][2] = {
    {":method", "GET"}, {":scheme", sess->use_tls ? "https" : "http"},
    {":path", "/"}, {":authority", sess->hostname},
  };
  for (size_t d = 0; d < 4; d++) {
    const char* key = defaults[d][0];
    int have = 0;
    for (uint32_t i = 0; i < st->nv_count; i++) {
      if (st->nvs[i].namelen == strlen(key) &&
          memcmp((const char*)st->nvs[i].name, key, strlen(key)) == 0) { have = 1; break; }
    }
    if (!have) {
      nghttp2_nv* grown = (nghttp2_nv*)realloc(st->nvs, (st->nv_count + 1) * sizeof(nghttp2_nv));
      if (!grown) continue;
      st->nvs = grown;
      nghttp2_nv* nv = &st->nvs[st->nv_count];
      nv->name = (uint8_t*)strdup(key); nv->namelen = strlen(key);
      nv->value = (uint8_t*)strdup(defaults[d][1]); nv->valuelen = strlen(defaults[d][1]);
      nv->flags = NGHTTP2_NV_FLAG_NO_COPY_NAME | NGHTTP2_NV_FLAG_NO_COPY_VALUE;
      st->nv_count++;
    }
  }
}

/* Create the JS-visible stream object and (if headers given) submit it. */
static JSValue h2_create_stream_object(JSContext* ctx, H2Session* sess, JSValueConst headers_val) {
  H2Stream* st = (H2Stream*)calloc(1, sizeof(H2Stream));
  if (!st) return JS_ThrowOutOfMemory(ctx);
  st->ctx = ctx; st->sess = sess;
  JSValue public_obj = JS_NewObject(ctx);
  st->obj = JS_DupValue(ctx, public_obj);  /* C-side strong ref, freed on stream close */
  JSValue chunks = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, chunks, "data", JS_NewArray(ctx));
  JS_SetPropertyStr(ctx, st->obj, "_chunks", chunks);
  JS_SetPropertyStr(ctx, st->obj, "write", JS_NewCFunction(ctx, h2_stream_write, "write", 1));
  JS_SetPropertyStr(ctx, st->obj, "end", JS_NewCFunction(ctx, h2_stream_end, "end", 0));
  JS_SetPropertyStr(ctx, st->obj, "on", JS_NewCFunction(ctx, h2_session_on, "on", 2));
  JS_SetPropertyStr(ctx, st->obj, "once", JS_NewCFunction(ctx, h2_session_on, "once", 2));
  JS_SetPropertyStr(ctx, st->obj, "_listeners", JS_NewObject(ctx));
  JS_SetPropertyStr(ctx, st->obj, "headers", JS_NewObject(ctx));
  ptr_set(ctx, st->obj, "_h2st", (uintptr_t)st);

  /* enumerate header keys via JS_GetOwnPropertyNames (JSPropertyEnum array) */
  JSPropertyEnum* ptab = NULL;
  uint32_t nk = 0;
  JS_GetOwnPropertyNames(ctx, &ptab, &nk, headers_val, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY);
  st->nv_count = nk;
  st->nvs = (nghttp2_nv*)calloc(nk ? nk : 1, sizeof(nghttp2_nv));
  for (uint32_t i = 0; i < nk; i++) {
    JSAtom atom = ptab[i].atom;
    JSValue v = JS_GetProperty(ctx, headers_val, atom);
    const char* vs = JS_ToCString(ctx, v);
    const char* ks = JS_AtomToCString(ctx, atom);
    if (ks && vs) {
      st->nvs[i].name = (uint8_t*)strdup(ks); st->nvs[i].namelen = strlen(ks);
      st->nvs[i].value = (uint8_t*)strdup(vs); st->nvs[i].valuelen = strlen(vs);
    }
    if (ks) JS_FreeCString(ctx, ks);
    if (vs) JS_FreeCString(ctx, vs);
    JS_FreeValue(ctx, v);
  }
  if (ptab) js_free(ctx, ptab);

  /* HTTP/2 requires all four pseudo-headers on a request; see
   * h2_ensure_pseudo_headers for the Node-compatible defaults. */
  h2_ensure_pseudo_headers(sess, st);

  nghttp2_data_provider dp; dp.source.ptr = st; dp.read_callback = cb_read_data;
  if (sess->session && JS_IsObject(headers_val)) {
    int32_t id = nghttp2_submit_request(sess->session, NULL, st->nvs, st->nv_count, &dp, st);
    st->id = id;
    st->next = sess->streams; sess->streams = st;
    nghttp2_session_send(sess->session);
  } else {
    /* Pending stream (session not up yet): h2_flush_pending submits it once
     * the session exists. The stream object is returned to JS immediately. */
    st->id = -1;
    st->next = sess->streams; sess->streams = st;
  }
  return public_obj;  /* JS owns this ref; st->obj is the C-side duplicate */
}

/* Drop queued requests without submitting (error/close path): frees the
 * headers refs so a failed connection does not leak the pending queue. */
static void h2_drop_pending(H2Session* sess) {
  H2PendingReq* p = (H2PendingReq*)sess->pending;
  sess->pending = NULL;
  while (p) {
    H2PendingReq* next = p->next;
    JS_FreeValue(sess->ctx, p->headers);
    free(p);
    p = next;
  }
}

/* Submit all requests queued before the session was ready (FIFO). Each JS
 * stream object created pre-connect holds a pending H2Stream (id=-1, empty
 * headers); fill in the queued headers now and submit it. */
static void h2_flush_pending(H2Session* sess) {
  if (!sess || !sess->session) return;
  /* The stack-built list is LIFO; reverse into FIFO order first. */
  H2PendingReq* rev = NULL;
  H2PendingReq* p = (H2PendingReq*)sess->pending;
  while (p) {
    H2PendingReq* next = p->next;
    p->next = rev;
    rev = p;
    p = next;
  }
  sess->pending = NULL;
  /* Pending streams (id == -1) were prepended; reverse to creation order. */
  H2Stream* ordered = NULL;
  H2Stream* st = sess->streams;
  while (st) {
    H2Stream* next = st->next;
    st->next = ordered;
    ordered = st;
    st = next;
  }
  sess->streams = ordered;
  st = ordered;
  while (rev && st) {
    H2PendingReq* pr = rev;
    rev = rev->next;
    if (st->id == -1) {
      /* Fill in headers (overwrite the empty set) and submit. */
      for (size_t i = 0; i < st->nv_count; i++) {
        free(st->nvs[i].name);
        free(st->nvs[i].value);
      }
      free(st->nvs);
      st->nvs = NULL; st->nv_count = 0;
      JSPropertyEnum* ptab = NULL;
      uint32_t nk = 0;
      JS_GetOwnPropertyNames(sess->ctx, &ptab, &nk, pr->headers, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY);
      st->nv_count = nk;
      st->nvs = (nghttp2_nv*)calloc(nk ? nk : 1, sizeof(nghttp2_nv));
      for (uint32_t i = 0; i < nk; i++) {
        JSAtom atom = ptab[i].atom;
        JSValue v = JS_GetProperty(sess->ctx, pr->headers, atom);
        const char* vs = JS_ToCString(sess->ctx, v);
        const char* ks = JS_AtomToCString(sess->ctx, atom);
        if (ks && vs) {
          st->nvs[i].name = (uint8_t*)strdup(ks); st->nvs[i].namelen = strlen(ks);
          st->nvs[i].value = (uint8_t*)strdup(vs); st->nvs[i].valuelen = strlen(vs);
        }
        if (ks) JS_FreeCString(sess->ctx, ks);
        if (vs) JS_FreeCString(sess->ctx, vs);
        JS_FreeValue(sess->ctx, v);
      }
      if (ptab) js_free(sess->ctx, ptab);
      h2_ensure_pseudo_headers(sess, st);
      nghttp2_data_provider dp; dp.source.ptr = st; dp.read_callback = cb_read_data;
      st->id = nghttp2_submit_request(sess->session, NULL, st->nvs, st->nv_count, &dp, st);
      nghttp2_session_send(sess->session);
    }
    st = st->next;
  }
  while (rev) { H2PendingReq* pr = rev; rev = rev->next; JS_FreeValue(sess->ctx, pr->headers); free(pr); }
}

static JSValue h2_session_request(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  H2Session* sess = (H2Session*)ptr_get(ctx, this_val, "_h2sess");
  if (!sess) return JS_ThrowTypeError(ctx, "http2 session closed");
  if (!sess->session) {
    /* Node semantics: queue requests made before the connection is ready. */
    if (argc < 1 || !JS_IsObject(argv[0])) return JS_ThrowTypeError(ctx, "request requires a headers object");
    H2PendingReq* pr = (H2PendingReq*)calloc(1, sizeof(H2PendingReq));
    if (!pr) return JS_ThrowOutOfMemory(ctx);
    pr->headers = JS_DupValue(ctx, argv[0]);
    pr->next = (H2PendingReq*)sess->pending;
    sess->pending = pr;
    /* Return a stream object immediately (Node behavior); its actual HTTP/2
     * stream id is assigned when the pending queue is flushed. */
    return h2_create_stream_object(ctx, sess, JS_UNDEFINED);
  }
  if (argc < 1 || !JS_IsObject(argv[0])) return JS_ThrowTypeError(ctx, "request requires a headers object");
  return h2_create_stream_object(ctx, sess, argv[0]);
}

static JSValue h2_session_on(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2 || !JS_IsFunction(ctx, argv[1])) return JS_DupValue(ctx, this_val);
  const char* ev = JS_ToCString(ctx, argv[0]);
  if (!ev) return JS_DupValue(ctx, this_val);
  JSValue listeners = JS_GetPropertyStr(ctx, this_val, "_listeners");
  JSValue arr = JS_GetPropertyStr(ctx, listeners, ev);
  if (!JS_IsArray(ctx, arr)) { arr = JS_NewArray(ctx); JS_SetPropertyStr(ctx, listeners, ev, JS_DupValue(ctx, arr)); }
  JS_SetPropertyUint32(ctx, arr, arr_len(ctx, arr), JS_DupValue(ctx, argv[1]));
  JS_FreeValue(ctx, arr); JS_FreeValue(ctx, listeners); JS_FreeCString(ctx, ev);
  return JS_DupValue(ctx, this_val);
}

static JSValue h2_session_close(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)argc; (void)argv;
  H2Session* sess = (H2Session*)ptr_get(ctx, this_val, "_h2sess");
  if (sess && !sess->destroyed) {
    sess->destroyed = true;
    if (sess->handshake_queued) {
      /* Handshake work is in flight on the thread pool; h2_handshake_done will
       * see destroyed=true (poll setup is skipped for destroyed sessions) and
       * release the obj_keep GC guard. Nothing else to free here: ssl/poll
       * teardown happens in done once the worker thread has finished. */
      h2_drop_pending(sess);
      return JS_UNDEFINED;
    }
    if (sess->poll_active) { uv_poll_stop(&sess->poll); uv_close((uv_handle_t*)&sess->poll, NULL); sess->poll_active = false; }
    if (sess->ssl) { jsrt_ssl_client_shutdown(sess->ssl); jsrt_ssl_client_free(sess->ssl); sess->ssl = NULL; }
    if (sess->hostname) { free(sess->hostname); sess->hostname = NULL; }
    uv_close((uv_handle_t*)&sess->tcp, NULL);
  }
  return JS_UNDEFINED;
}

/* Feed decrypted/plaintext bytes to nghttp2 and flush any resulting frames. */
static void h2_feed(H2Session* sess, const uint8_t* data, size_t len) {
  if (!sess || !sess->session || sess->destroyed) return;
  ssize_t r = nghttp2_session_mem_recv(sess->session, data, len);
  if (r > 0) nghttp2_session_send(sess->session);
}

/* TLS (memory-BIO) ciphertext read callback: libuv delivers TLS records;
 * feed them into SSL and drain decrypted application data into nghttp2. */
static void h2_tls_read(uv_stream_t* stream, ssize_t nread, const uv_buf_t* buf) {
  H2Session* sess = (H2Session*)stream->data;
  if (nread <= 0) {
    if (buf && buf->base) free(buf->base);
    if (nread < 0 && sess && !sess->destroyed) {
      sess->destroyed = true;
    }
    return;
  }
  if (!sess || sess->destroyed || !sess->tls_ready) {
    if (buf && buf->base) free(buf->base);
    return;
  }
  int fed = jsrt_ssl_client_feed_ciphertext(sess->ssl, buf->base, (int)nread);
  if (buf && buf->base) free(buf->base);
  if (fed != 0) {
    sess->destroyed = true;
    return;
  }
  /* Drain all decrypted application data. */
  uint8_t appbuf[16384];
  for (;;) {
    int n = jsrt_ssl_client_read(sess->ssl, appbuf, (int)sizeof(appbuf));
    if (n > 0) {
      h2_feed(sess, appbuf, (size_t)n);
      if (sess->destroyed) break;
    } else if (n == 0) {
      sess->destroyed = true;  /* clean EOF */
      break;
    } else {
      break;  /* WANT_READ: wait for more ciphertext */
    }
  }
}

/* h2c (cleartext) stream read callback. */
static void h2_read(uv_stream_t* stream, ssize_t nread, const uv_buf_t* buf) {
  H2Session* sess = (H2Session*)stream->data;
  if (nread > 0 && sess) h2_feed(sess, (const uint8_t*)buf->base, (size_t)nread);
  if (buf->base) free(buf->base);
  if (nread < 0 && sess) sess->destroyed = true;
}
static void h2_alloc(uv_handle_t* h, size_t s, uv_buf_t* b) { (void)h; b->base = malloc(s); b->len = s; }

/* TLS readability callback: SSL owns the fd, so we read decrypted application
 * data via SSL_read (never via uv_read). Drain until WANT_READ/EOF. */
/* TLS memory-BIO mode no longer uses uv_poll (libuv allows one active io
 * watcher per fd; the tcp handle owns it). h2_tls_read drives the SSL object. */
static void h2_poll_cb(uv_poll_t* handle, int status, int events) {
  (void)handle; (void)status; (void)events;
}

static int cb_on_invalid_frame(nghttp2_session* s, const nghttp2_frame* frame, int error_code, void* ud) {
  (void)s; (void)frame; (void)error_code; (void)ud;
  return 0;
}

/* Run the blocking TLS handshake on the libuv threadpool so the JS event loop
 * stays responsive. The socket is made blocking for the duration of the
 * handshake; it is restored to non-blocking in the completion callback. */
static void h2_handshake_work(uv_work_t* req) {
  H2Session* sess = (H2Session*)req->data;
  if (!sess) return;

  if (!jsrt_ssl_global_init()) { JSRT_Debug("h2: SSL global init failed"); sess->tls_ready = false; return; }
  sess->ssl = jsrt_ssl_client_new();
  if (!sess->ssl) { JSRT_Debug("h2: SSL client alloc failed"); sess->tls_ready = false; return; }

  /* ALPN must be advertised before setup (setup applies it to the SSL object). */
  jsrt_ssl_client_set_alpn(sess->ssl, "h2");

  uv_os_fd_t fd = (uv_os_fd_t)(intptr_t)-1;
  uv_fileno((uv_handle_t*)&sess->tcp, &fd);

  int sr = jsrt_ssl_client_setup(sess->ssl, (int)(intptr_t)fd, sess->hostname);

  if (sr != 0) { JSRT_Debug("h2: ssl setup failed=%d", sr); sess->tls_ready = false; return; }
  int hr = jsrt_ssl_client_handshake(sess->ssl);

  sess->tls_ready = (hr == 1);
  /* We advertise only "h2", so a successful handshake with a cooperating
   * server means h2 was selected. The ALPN string getter is advisory only;
   * some OpenSSL symbol setups return an unreliable copy, so don't gate on it. */
  (void)jsrt_ssl_client_get_alpn;
}

static void h2_handshake_done(uv_work_t* req, int status) {
  H2Session* sess = (H2Session*)req->data;
  if (!sess) return;

  /* Drop the GC guard set when the work was queued (after all emit paths). */
  JSValue keep = sess->obj_keep;
  sess->obj_keep = JS_UNDEFINED;
  sess->handshake_queued = false;

  /* Restore non-blocking mode for the uv_poll-driven data path. */
  if (sess->saved_flags_valid) {
    uv_os_fd_t fd = (uv_os_fd_t)(intptr_t)-1;
    uv_fileno((uv_handle_t*)&sess->tcp, &fd);
    if ((int)(intptr_t)fd >= 0) {
#ifndef _WIN32
      fcntl((int)(intptr_t)fd, F_SETFL, sess->orig_fd_flags | O_NONBLOCK);
#else
      u_long mode = 1;
      ioctlsocket((SOCKET)(intptr_t)fd, FIONBIO, &mode);
#endif
    }
  }
  sess->saved_flags_valid = false;

  if (status != 0 || !sess->tls_ready) {
    h2_drop_pending(sess);
    emit(sess->ctx, sess->obj, "error", 0, NULL);
    JS_FreeValue(sess->ctx, keep);
    return;
  }

  /* TLS data path uses memory BIOs: libuv owns the socket (uv_read/uv_write),
   * SSL processes bytes through memory BIOs. uv_poll cannot be used here:
   * libuv supports only one active io watcher per fd, and the tcp handle's
   * watcher (from uv_tcp_connect) suppresses poll events forever. */
  if (jsrt_ssl_client_switch_to_memory_bio(sess->ssl) != 0) {
    h2_drop_pending(sess);
    emit(sess->ctx, sess->obj, "error", 0, NULL);
    JS_FreeValue(sess->ctx, keep);
    return;
  }

  /* Start the HTTP/2 session exactly like the h2c path. */
  nghttp2_session_callbacks* cbs;
  nghttp2_session_callbacks_new(&cbs);
  nghttp2_session_callbacks_set_send_callback(cbs, cb_send);
  nghttp2_session_callbacks_set_on_header_callback(cbs, cb_on_header);
  nghttp2_session_callbacks_set_on_data_chunk_recv_callback(cbs, (nghttp2_on_data_chunk_recv_callback)cb_on_data);
  nghttp2_session_callbacks_set_on_stream_close_callback(cbs, cb_on_stream_close);
  nghttp2_session_callbacks_set_on_invalid_frame_recv_callback(cbs, cb_on_invalid_frame);
  nghttp2_session_callbacks_set_on_frame_recv_callback(cbs, cb_on_frame_recv);
  nghttp2_session_client_new(&sess->session, cbs, sess);
  nghttp2_session_callbacks_del(cbs);

  /* Client connection preface SETTINGS (RFC 7540 §3.5): nghttp2 emits the
   * 24-byte magic automatically but never submits SETTINGS itself. Without
   * it, servers treat our HEADERS as a protocol error and close the
   * connection. */
  nghttp2_submit_settings(sess->session, NGHTTP2_FLAG_NONE, NULL, 0);

  /* Emit the client preface (24-byte magic) + SETTINGS via cb_send, which now
   * drains the memory-BIO output into uv_write. */
  nghttp2_session_send(sess->session);

  /* libuv is the sole reader of the socket; decrypted frames arrive through
   * h2_tls_read -> SSL_read -> nghttp2. */
  uv_read_start((uv_stream_t*)&sess->tcp, h2_alloc, h2_tls_read);
  h2_flush_pending(sess);
  emit(sess->ctx, sess->obj, "connect", 0, NULL);
  JS_FreeValue(sess->ctx, keep);
}

static void h2_on_connect(uv_connect_t* req, int status) {
  H2Session* sess = (H2Session*)req->data;
  free(req);
  if (status < 0 || !sess) { if (sess) emit(sess->ctx, sess->obj, "error", 0, NULL); return; }

  if (sess->use_tls) {
    /* Force the socket into blocking mode for the threadpool handshake;
     * save flags so we can restore non-blocking before uv_poll takes over. */
    uv_os_fd_t fd = (uv_os_fd_t)(intptr_t)-1;
    uv_fileno((uv_handle_t*)&sess->tcp, &fd);
    if ((int)(intptr_t)fd >= 0) {
#ifndef _WIN32
      sess->orig_fd_flags = fcntl((int)(intptr_t)fd, F_GETFL, 0);
      if (sess->orig_fd_flags >= 0) {
        fcntl((int)(intptr_t)fd, F_SETFL, sess->orig_fd_flags & ~O_NONBLOCK);
        sess->saved_flags_valid = true;
      }
#else
      u_long mode = 0;  /* blocking */
      ioctlsocket((SOCKET)(intptr_t)fd, FIONBIO, &mode);
      sess->saved_flags_valid = true;
#endif
    }
    sess->handshake_req.data = sess;
    sess->handshake_queued = true;
    sess->obj_keep = JS_DupValue(sess->ctx, sess->obj); /* GC guard: emit in done callback */
    uv_queue_work(sess->tcp.loop, &sess->handshake_req, h2_handshake_work, h2_handshake_done);
    return;
  }

  nghttp2_session_callbacks* cbs;
  nghttp2_session_callbacks_new(&cbs);
  nghttp2_session_callbacks_set_send_callback(cbs, cb_send);
  nghttp2_session_callbacks_set_on_header_callback(cbs, cb_on_header);
  nghttp2_session_callbacks_set_on_data_chunk_recv_callback(cbs, (nghttp2_on_data_chunk_recv_callback)cb_on_data);
  nghttp2_session_callbacks_set_on_stream_close_callback(cbs, cb_on_stream_close);
  nghttp2_session_callbacks_set_on_invalid_frame_recv_callback(cbs, cb_on_invalid_frame);
  nghttp2_session_callbacks_set_on_frame_recv_callback(cbs, cb_on_frame_recv);
  nghttp2_session_client_new(&sess->session, cbs, sess);
  nghttp2_session_callbacks_del(cbs);

  /* Client connection preface SETTINGS (see h2_handshake_done). */
  nghttp2_submit_settings(sess->session, NGHTTP2_FLAG_NONE, NULL, 0);

  /* h2c prior knowledge: nghttp2 emits the 24-byte client preface on the
   * first nghttp2_session_send() (observed: 24-byte preface frame). */
  nghttp2_session_send(sess->session);
  uv_read_start((uv_stream_t*)&sess->tcp, h2_alloc, h2_read);
  h2_flush_pending(sess);
  emit(sess->ctx, sess->obj, "connect", 0, NULL);
}

/* DNS resolution for http2.connect: uv_ip4_addr() does NOT resolve hostnames,
 * so use libuv's threadpool-backed getaddrinfo and connect in its callback. */
typedef struct H2ResolveReq {
  uv_getaddrinfo_t req;
  H2Session* sess;
  int port;
} H2ResolveReq;

static void h2_on_resolved(uv_getaddrinfo_t* req, int status, struct addrinfo* res) {
  H2ResolveReq* rreq = (H2ResolveReq*)req->data;
  H2Session* sess = rreq->sess;
  if (status < 0 && sess) {
    /* getaddrinfo failed (Android bionic static): wire-protocol fallback. */
    res = jsrt_dns_build_addrs(sess->hostname, AF_INET, 0);
    if (res) status = 0;
  }
  if (status < 0 || !res || !sess) {
    if (sess) { h2_drop_pending(sess); emit(sess->ctx, sess->obj, "error", 0, NULL); }
    if (res) uv_freeaddrinfo(res);
    free(rreq);
    return;
  }
  uv_connect_t* creq = (uv_connect_t*)malloc(sizeof(uv_connect_t));
  if (!creq) { emit(sess->ctx, sess->obj, "error", 0, NULL); uv_freeaddrinfo(res); free(rreq); return; }
  creq->data = sess;
  struct sockaddr_in addr;
  memcpy(&addr, res->ai_addr, sizeof(addr));
  int port = rreq->port;
  uv_freeaddrinfo(res);
  free(rreq);
  /* Stamp the real port: the DNS fallback chain (jsrt_dns_build_addrs) parses
   * addresses with service=NULL so ai_addr carries port 0. */
  addr.sin_port = htons((uint16_t)port);
  int rc = uv_tcp_connect(creq, &sess->tcp, (const struct sockaddr*)&addr, h2_on_connect);
  if (rc < 0) emit(sess->ctx, sess->obj, "error", 0, NULL);
}

JSValue jsrt_http2_connect(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)this_val;
  if (argc < 1 || !JS_IsString(argv[0])) return JS_ThrowTypeError(ctx, "http2.connect requires authority");
  const char* url = JS_ToCString(ctx, argv[0]);
  if (!url) return JS_EXCEPTION;
  const char* p = url;
  bool use_tls = false;
  if (strncmp(p, "https://", 8) == 0) { p += 8; use_tls = true; }
  else if (strncmp(p, "http://", 7) == 0) p += 7;
  char host[256] = "localhost"; int port = use_tls ? 443 : 80;
  const char* slash = strchr(p, '/'); size_t hlen = slash ? (size_t)(slash - p) : strlen(p);
  if (hlen >= sizeof(host)) hlen = sizeof(host) - 1;
  memcpy(host, p, hlen); host[hlen] = 0;
  char* colon = NULL;
  if (host[0] == '[') {
    char* bracket_end = strchr(host, ']');
    if (bracket_end && bracket_end[1] == ':') colon = bracket_end + 1;
  } else {
    colon = strrchr(host, ':');
  }
  if (colon) { port = atoi(colon + 1); *colon = 0; }
  JS_FreeCString(ctx, url);

  JSRT_Runtime* rt = JS_GetContextOpaque(ctx);
  if (!rt || !rt->uv_loop) return JS_ThrowTypeError(ctx, "event loop unavailable");
  H2Session* sess = (H2Session*)calloc(1, sizeof(H2Session));
  sess->ctx = ctx;
  sess->obj = JS_NewObject(ctx);
  /* GC guard: DNS resolution and the TLS handshake run outside the JS call
   * stack, so nothing on the JS heap may still reference sess->obj. Hold a
   * C-side strong ref until the session reaches connect/error (released in
   * h2_on_resolved / h2_on_connect / h2_handshake_done). Without it, a GC
   * pass during resolution frees obj and the completion callbacks emit on a
   * dangling JSValue (observed as SIGSEGV in js_hybrid_free_object_root). */
  sess->obj_keep = JS_DupValue(ctx, sess->obj);
  ptr_set(ctx, sess->obj, "_h2sess", (uintptr_t)sess);
  JS_SetPropertyStr(ctx, sess->obj, "request", JS_NewCFunction(ctx, h2_session_request, "request", 1));
  JS_SetPropertyStr(ctx, sess->obj, "close", JS_NewCFunction(ctx, h2_session_close, "close", 0));
  sess->use_tls = use_tls;
  sess->hostname = strdup(host);
  JS_SetPropertyStr(ctx, sess->obj, "encrypted", JS_NewBool(ctx, use_tls));
  /* EventEmitter methods on the session (listeners stored in _listeners). */
  JS_SetPropertyStr(ctx, sess->obj, "_listeners", JS_NewObject(ctx));
  JS_SetPropertyStr(ctx, sess->obj, "on", JS_NewCFunction(ctx, h2_session_on, "on", 2));
  JS_SetPropertyStr(ctx, sess->obj, "once", JS_NewCFunction(ctx, h2_session_on, "once", 2));

  uv_tcp_init(rt->uv_loop, &sess->tcp);
  sess->tcp.data = sess;
  H2ResolveReq* rreq = (H2ResolveReq*)malloc(sizeof(H2ResolveReq));
  if (!rreq) { uv_close((uv_handle_t*)&sess->tcp, NULL); return JS_ThrowOutOfMemory(ctx); }
  memset(rreq, 0, sizeof(*rreq));
  rreq->sess = sess;
  rreq->port = port;
  rreq->req.data = rreq;
  struct addrinfo hints;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  char portstr[16];
  snprintf(portstr, sizeof(portstr), "%d", port);
  int ures = uv_getaddrinfo(rt->uv_loop, &rreq->req, h2_on_resolved, host, portstr, &hints);
  if (ures < 0) { free(rreq); uv_close((uv_handle_t*)&sess->tcp, NULL); emit(ctx, sess->obj, "error", 0, NULL); }
  return sess->obj;
}

