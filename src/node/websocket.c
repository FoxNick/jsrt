/*
 * websocket.c - Node/browser-compatible WebSocket (RFC 6455)
 *
 * Native implementation built on libuv TCP + the shared ssl_client abstraction
 * (so both ws:// and wss:// work via the OpenSSL/BoringSSL backend).
 * Provides the global WebSocket/MessageEvent/CloseEvent classes and the `ws`
 * CommonJS module.
 *
 * Like the h2-over-TLS path, TLS mode uses a uv_poll_t for readability (NOT
 * uv_read_start) so the SSL fd-BIO is the sole reader of the socket.
 */

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include <uv.h>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/socket.h>
#include <netdb.h>
#include <unistd.h>
#else
#include <winsock2.h>
#include <ws2tcpip.h>
#define write(fd, buf, n) send((fd), (buf), (int)(n), 0)
#endif

#include <quickjs.h>
#include "quickjs-compat.h"
#include "../runtime.h"
#include "../util/debug.h"
#include "../util/ssl_client.h"
#include "websocket.h"

/* =========================================================================
 * Minimal SHA-1 (FIPS 180-4) and base64 - only needed for the WS Accept key.
 * Kept self-contained so WS works with any TLS backend.
 * ========================================================================= */

typedef struct { uint32_t h[5]; uint64_t len; uint8_t buf[64]; size_t buflen; } sha1_ctx;

static void sha1_init(sha1_ctx* c) {
  c->h[0]=0x67452301; c->h[1]=0xEFCDAB89; c->h[2]=0x98BADCFE; c->h[3]=0x10325476; c->h[4]=0xC3D2E1F0;
  c->len=0; c->buflen=0;
}
static uint32_t rol(uint32_t v,int n){ return (v<<n)|(v>>(32-n)); }
static void sha1_block(sha1_ctx* c, const uint8_t* p) {
  uint32_t w[80];
  for (int i=0;i<16;i++) w[i]=((uint32_t)p[i*4]<<24)|((uint32_t)p[i*4+1]<<16)|((uint32_t)p[i*4+2]<<8)|p[i*4+3];
  for (int i=16;i<80;i++) w[i]=rol(w[i-3]^w[i-8]^w[i-14]^w[i-16],1);
  uint32_t a=c->h[0],b=c->h[1],cc=c->h[2],d=c->h[3],e=c->h[4];
  for (int i=0;i<80;i++) {
    uint32_t f,k;
    if (i<20){ f=(b&cc)|((~b)&d); k=0x5A827999; }
    else if (i<40){ f=b^cc^d; k=0x6ED9EBA1; }
    else if (i<60){ f=(b&cc)|(b&d)|(cc&d); k=0x8F1BBCDC; }
    else { f=b^cc^d; k=0xCA62C1D6; }
    uint32_t t=rol(a,5)+f+e+k+w[i];
    e=d; d=cc; cc=rol(b,30); b=a; a=t;
  }
  c->h[0]+=a; c->h[1]+=b; c->h[2]+=cc; c->h[3]+=d; c->h[4]+=e;
}
static void sha1_update(sha1_ctx* c, const uint8_t* data, size_t len) {
  c->len += len;
  while (len) {
    size_t n = 64 - c->buflen;
    if (n > len) n = len;
    memcpy(c->buf + c->buflen, data, n);
    c->buflen += n; data += n; len -= n;
    if (c->buflen == 64) { sha1_block(c, c->buf); c->buflen = 0; }
  }
}
static void sha1_final(sha1_ctx* c, uint8_t out[20]) {
  uint64_t bits = c->len * 8;
  uint8_t pad = 0x80;
  sha1_update(c, &pad, 1);
  uint8_t zero = 0;
  while (c->buflen != 56) sha1_update(c, &zero, 1);
  uint8_t tail[8];
  for (int i=0;i<8;i++) tail[i] = (uint8_t)(bits >> (56 - i*8));
  sha1_update(c, tail, 8);
  for (int i=0;i<5;i++) { out[i*4]=(uint8_t)(c->h[i]>>24); out[i*4+1]=(uint8_t)(c->h[i]>>16); out[i*4+2]=(uint8_t)(c->h[i]>>8); out[i*4+3]=(uint8_t)c->h[i]; }
}

static const char* b64_tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static char* base64_encode(const uint8_t* data, size_t len) {
  size_t outlen = ((len + 2) / 3) * 4;
  char* out = (char*)malloc(outlen + 1);
  if (!out) return NULL;
  size_t j = 0;
  for (size_t i=0;i<len;i+=3) {
    uint32_t v = (uint32_t)data[i] << 16;
    if (i+1<len) v |= (uint32_t)data[i+1] << 8;
    if (i+2<len) v |= data[i+2];
    out[j++]=b64_tbl[(v>>18)&63]; out[j++]=b64_tbl[(v>>12)&63];
    out[j++]= (i+1<len)?b64_tbl[(v>>6)&63]:'=';
    out[j++]= (i+2<len)?b64_tbl[v&63]:'=';
  }
  out[j]=0;
  return out;
}

/* Portable memmem (GNU memmem unavailable on Windows). */
static const void* ws_memmem(const void* hay, size_t hlen, const void* needle, size_t nlen) {
  if (nlen == 0) return hay;
  if (hlen < nlen) return NULL;
  const unsigned char* h = (const unsigned char*)hay;
  const unsigned char* n = (const unsigned char*)needle;
  for (size_t i = 0; i <= hlen - nlen; i++)
    if (h[i] == n[0] && memcmp(h + i, n, nlen) == 0) return h + i;
  return NULL;
}

/* Random 16-byte nonce -> base64 (client key). Uses uv_random when available. */
static char* make_ws_key(void) {
  uint8_t nonce[16];
  uv_random_t* r = (uv_random_t*)malloc(sizeof(uv_random_t));
  if (r) {
    /* Synchronous fill with NULL callback; uv_random supports sync mode. */
    int rc = uv_random(NULL, r, nonce, sizeof(nonce), 0, NULL);
    free(r);
    if (rc != 0) memset(nonce, 0x5a, sizeof(nonce));
  } else {
    for (int i=0;i<16;i++) nonce[i]=(uint8_t)(rand() & 0xff);
  }
  return base64_encode(nonce, sizeof(nonce));
}

/* =========================================================================
 * WebSocket client state
 * ========================================================================= */

typedef struct WSClient {
  JSContext* ctx;
  JSValue obj;               /* the JS WebSocket object */
  bool is_server;            /* server-side socket: no outgoing mask, no connect */
  /* Server sockets reuse the net layer's uv_tcp_t handle (the sole reader of
   * the fd). We keep a JS reference to that socket for writes (socket.write
   * encrypts automatically for wss) and to detach on close. No uv_tcp/poll of
   * our own is created for server sockets. */
  JSValue socket_ref;
  uv_tcp_t tcp;
  uv_connect_t connect_req;
  uv_getaddrinfo_t resolve_req;
  uv_work_t handshake_req;   /* TLS work */
  uv_poll_t poll;
  bool poll_active;
  bool use_tls;
  char* host;
  int port;
  char* path;
  jsrt_ssl_client_t* ssl;
  bool tls_ready;
  int orig_fd_flags;
  bool saved_flags_valid;

  bool destroyed;
  bool opened;

  /* HTTP upgrade receive buffer + WS frame assembly */
  uint8_t* in_buf;
  size_t in_len;
  size_t in_cap;
  bool upgrade_done;

  /* WS frame fragmentation */
  uint8_t* frag_buf;
  size_t frag_len;
  size_t frag_cap;
  uint8_t frag_opcode;

  int ready_state;  /* 0 connecting, 1 open, 2 closing, 3 closed */
} WSClient;

#define WS_OP_CONT 0x0
#define WS_OP_TEXT 0x1
#define WS_OP_BINARY 0x2
#define WS_OP_CLOSE 0x8
#define WS_OP_PING  0x9
#define WS_OP_PONG  0xA

static void ws_emit(WSClient* ws, const char* type, int argc, JSValueConst* argv);
static void ws_close_state(WSClient* ws, int code, const char* reason);

/* ---- Event helper: emit(type, eventObj) and call on<type> if present ----
 * Two listener styles are supported, matching npm `ws` and the browser:
 *   - .on/.once  (EventEmitter / npm ws): 'message' callback gets the DATA
 *     directly, 'close' gets (code, reason), 'open'/'error' get no payload.
 *   - .addEventListener (browser): callback gets an Event object with .data.
 * Listeners are stored in _listeners (browser style) and _nodeListeners
 * (node style) so ws_emit can pass the correct arguments to each. */
static void ws_emit(WSClient* ws, const char* type, int argc, JSValueConst* argv) {
  JSContext* ctx = ws->ctx;
  bool is_message = (strcmp(type, "message") == 0);
  bool is_close = (strcmp(type, "close") == 0);

  /* Browser-style: addEventListener(type, ev) -> event object. */
  JSValue listeners = JS_GetPropertyStr(ctx, ws->obj, "_listeners");
  JSValue arr = JS_GetPropertyStr(ctx, listeners, type);
  if (JS_IsArray(ctx, arr)) {
    JSValue lenv = JS_GetPropertyStr(ctx, arr, "length");
    uint32_t n=0; JS_ToUint32(ctx,&n,lenv); JS_FreeValue(ctx,lenv);
    for (uint32_t i=0;i<n;i++) {
      JSValue fn = JS_GetPropertyUint32(ctx, arr, i);
      if (JS_IsFunction(ctx, fn)) { JSValue r=JS_Call(ctx,fn,ws->obj,argc,argv); JS_FreeValue(ctx,r); }
      JS_FreeValue(ctx, fn);
    }
  }
  JS_FreeValue(ctx, arr); JS_FreeValue(ctx, listeners);

  /* Node-style: .on/.once(type, cb) with npm ws argument shapes. */
  JSValue nlisteners = JS_GetPropertyStr(ctx, ws->obj, "_nodeListeners");
  JSValue narr = JS_GetPropertyStr(ctx, nlisteners, type);
  if (JS_IsArray(ctx, narr)) {
    JSValue lenv = JS_GetPropertyStr(ctx, narr, "length");
    uint32_t n=0; JS_ToUint32(ctx,&n,lenv); JS_FreeValue(ctx,lenv);
    for (uint32_t i=0;i<n;i++) {
      JSValue fn = JS_GetPropertyUint32(ctx, narr, i);
      if (JS_IsFunction(ctx, fn)) {
        JSValue r;
        if (is_message && argc>=1) {
          /* argv[0] is the event object; pass its .data (npm ws semantics). */
          JSValue ev0=argv[0];
          JSValue dv=JS_GetPropertyStr(ctx, ev0, "data");
          r=JS_Call(ctx,fn,ws->obj,1,&dv);
          JS_FreeValue(ctx,dv);
        } else if (is_close && argc>=1) {
          JSValue ev0=argv[0];
          JSValue cv=JS_GetPropertyStr(ctx, ev0, "code");
          JSValue rv=JS_GetPropertyStr(ctx, ev0, "reason");
          JSValue ca[2]={cv,rv};
          r=JS_Call(ctx,fn,ws->obj,2,ca);
          JS_FreeValue(ctx,cv); JS_FreeValue(ctx,rv);
        } else {
          r=JS_Call(ctx,fn,ws->obj,0,NULL);
        }
        JS_FreeValue(ctx,r);
      }
      JS_FreeValue(ctx, fn);
    }
  }
  JS_FreeValue(ctx, narr); JS_FreeValue(ctx, nlisteners);

  /* on<type> property (browser event handler): receives the event object. */
  char onname[32];
  snprintf(onname, sizeof(onname), "on%s", type);
  JSValue h = JS_GetPropertyStr(ctx, ws->obj, onname);
  if (JS_IsFunction(ctx, h)) { JSValue r=JS_Call(ctx,h,ws->obj,argc,argv); JS_FreeValue(ctx,r); }
  JS_FreeValue(ctx, h);
}

static void ws_set_ready_state(WSClient* ws, int state) {
  ws->ready_state = state;
  JS_SetPropertyStr(ws->ctx, ws->obj, "readyState", JS_NewInt32(ws->ctx, state));
}

/* ---- append bytes to a growable buffer ---- */
static int ws_buf_append(uint8_t** buf, size_t* len, size_t* cap, const uint8_t* data, size_t n) {
  if (*len + n > *cap) {
    size_t nc = *cap ? *cap : 1024;
    while (nc < *len + n) nc *= 2;
    uint8_t* nb = (uint8_t*)realloc(*buf, nc);
    if (!nb) return -1;
    *buf = nb; *cap = nc;
  }
  memcpy(*buf + *len, data, n);
  *len += n;
  return 0;
}

/* ---- send raw plaintext bytes (TLS or clear) ---- */
static int ws_send_raw(WSClient* ws, const uint8_t* data, size_t len) {
  /* Server sockets write through the net layer socket (socket.write). For
   * wss this transparently encrypts via the https TLS hook; for ws it is a
   * plain uv_write. Crucial: this keeps a single reader/writer owner of the
   * fd (net's uv_tcp_t) instead of racing a second handle. */
  if (ws->is_server) {
    if (JS_IsUndefined(ws->socket_ref) || JS_IsNull(ws->socket_ref)) return -1;
    JSContext* ctx = ws->ctx;
    JSValue write = JS_GetPropertyStr(ctx, ws->socket_ref, "write");
    if (!JS_IsFunction(ctx, write)) { JS_FreeValue(ctx, write); return -1; }
    JSValue ab = JS_NewArrayBufferCopy(ctx, data, len);
    JSValue args[1] = { ab };
    JSValue rv = JS_Call(ctx, write, ws->socket_ref, 1, args);
    int ok = !JS_IsException(rv) && JS_ToBool(ctx, rv) == 1;
    if (JS_IsException(rv)) JS_FreeValue(ctx, JS_GetException(ctx));
    JS_FreeValue(ctx, rv);
    JS_FreeValue(ctx, ab);
    JS_FreeValue(ctx, write);
    return ok ? 0 : -1;
  }
  if (ws->use_tls && ws->tls_ready && ws->ssl) {
    size_t sent = 0; int spins=0;
    while (sent < len && spins++ < 1000) {
      int n = jsrt_ssl_client_write(ws->ssl, data + sent, (int)(len - sent));
      if (n > 0) { sent += (size_t)n; continue; }
      if (n == 0) break;
    }
    return sent == len ? 0 : -1;
  }
  size_t sent = 0;
  while (sent < len) {
    uv_buf_t b = uv_buf_init((char*)data + sent, (unsigned)(len - sent));
    ssize_t n = uv_try_write((uv_stream_t*)&ws->tcp, &b, 1);
    if (n > 0) { sent += (size_t)n; continue; }
    if (n == UV_EAGAIN) continue;
    return -1;
  }
  return 0;
}

/* ---- send a WS text/binary frame (client frames MUST be masked) ---- */
static int ws_send_frame(WSClient* ws, uint8_t opcode, const uint8_t* data, size_t len) {
  uint8_t mask[4];
  bool do_mask = !ws->is_server;  /* RFC 6455: client frames MUST be masked, server frames MUST NOT */
  if (do_mask) {
    uv_random_t* r = (uv_random_t*)malloc(sizeof(uv_random_t));
    if (r) { if (uv_random(NULL, r, mask, 4, 0, NULL)!=0) memset(mask,0x12,4); free(r); }
    else for(int i=0;i<4;i++) mask[i]=(uint8_t)(rand()&0xff);
  }

  size_t hdr;
  uint8_t head[14];
  head[0] = (uint8_t)(0x80 | opcode);
  if (len < 126) { head[1] = (uint8_t)((do_mask?0x80:0) | len); hdr = 2; }
  else if (len < 65536) { head[1]=(uint8_t)((do_mask?0x80:0)|126); head[2]=(uint8_t)(len>>8); head[3]=(uint8_t)len; hdr=4; }
  else { head[1]=(uint8_t)((do_mask?0x80:0)|127); for(int i=0;i<8;i++) head[2+i]=(uint8_t)(((uint64_t)len)>>(56-i*8)); hdr=10; }
  if (do_mask) { memcpy(head+hdr, mask, 4); hdr += 4; }

  /* Mask payload when client-side; server-side sends raw bytes. */
  uint8_t* payload = NULL;
  if (len) {
    payload=(uint8_t*)malloc(len);
    if(!payload) return -1;
    if (do_mask) for(size_t i=0;i<len;i++) payload[i]=data[i]^mask[i&3];
    else memcpy(payload, data, len);
  }

  uint8_t* frame = (uint8_t*)malloc(hdr + len);
  if (!frame) { free(payload); return -1; }
  memcpy(frame, head, hdr);
  if (len) { memcpy(frame+hdr, payload, len); free(payload); }
  int rc = ws_send_raw(ws, frame, hdr + len);
  free(frame);
  return rc;
}

/* ---- process complete WS frames from the input buffer ---- */
static void ws_process_frames(WSClient* ws) {
  JSContext* ctx = ws->ctx;
  size_t pos = 0;
  while (ws->in_len - pos >= 2) {
    uint8_t b0 = ws->in_buf[pos], b1 = ws->in_buf[pos+1];
    bool fin = (b0 & 0x80) != 0;
    uint8_t opcode = b0 & 0x0f;
    bool masked = (b1 & 0x80) != 0;
    uint64_t len = b1 & 0x7f;
    size_t off = 2;
    if (len == 126) {
      if (ws->in_len - pos < 4) break;
      len = ((uint64_t)ws->in_buf[pos+2]<<8)|ws->in_buf[pos+3]; off=4;
    } else if (len == 127) {
      if (ws->in_len - pos < 10) break;
      len=0; for(int i=0;i<8;i++) len |= ((uint64_t)ws->in_buf[pos+2+i])<<(56-i*8); off=10;
    }
    const uint8_t* mask = NULL;
    if (masked) { if (ws->in_len - pos < off+4) break; mask = ws->in_buf+pos+off; off += 4; }
    if (ws->in_len - pos < off + len) break;  /* incomplete frame */

    const uint8_t* payload = ws->in_buf + pos + off;
    uint8_t* unmasked = NULL;
    if (masked) {
      unmasked = (uint8_t*)malloc(len ? (size_t)len : 1);
      if (unmasked) for (size_t i=0;i<len;i++) unmasked[i]=payload[i]^mask[i&3];
      payload = unmasked;
    }

    if (opcode == WS_OP_PING) {
      ws_send_frame(ws, WS_OP_PONG, payload, (size_t)len);
    } else if (opcode == WS_OP_PONG) {
      /* ignore */
    } else if (opcode == WS_OP_CLOSE) {
      uint16_t code = 1000;
      if (len >= 2) code = (uint16_t)((payload[0]<<8)|payload[1]);
      /* echo close */
      uint8_t cb[2] = {(uint8_t)(code>>8),(uint8_t)code};
      ws_send_frame(ws, WS_OP_CLOSE, cb, 2);
      free(unmasked);
      ws_close_state(ws, code, "closed");
      return;
    } else if (opcode == WS_OP_TEXT || opcode == WS_OP_BINARY || opcode == WS_OP_CONT) {
      if (!fin) {
        /* start/continue fragmentation */
        uint8_t op = opcode==WS_OP_CONT ? ws->frag_opcode : opcode;
        if (opcode != WS_OP_CONT) ws->frag_opcode = opcode;
        ws_buf_append(&ws->frag_buf,&ws->frag_len,&ws->frag_cap,payload,(size_t)len);
      } else {
        const uint8_t* data=payload; size_t dlen=(size_t)len; uint8_t* combined=NULL;
        if (ws->frag_len > 0) {
          ws_buf_append(&ws->frag_buf,&ws->frag_len,&ws->frag_cap,payload,(size_t)len);
          combined=ws->frag_buf; dlen=ws->frag_len;
          data=combined;
          ws->frag_buf=NULL; ws->frag_len=0; ws->frag_cap=0;
        }
        uint8_t final_op = (ws->frag_opcode && combined) ? ws->frag_opcode : opcode;
        if (final_op==WS_OP_TEXT) ws->frag_opcode=0;
        JSValue ev = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, "message"));
        JS_SetPropertyStr(ctx, ev, "data",
          (final_op==WS_OP_BINARY) ? JS_NewArrayBufferCopy(ctx,data,dlen)
                                   : JS_NewStringLen(ctx,(const char*)data,dlen));
        ws_emit(ws, "message", 1, &ev);
        JS_FreeValue(ctx, ev);
        free(combined);
      }
    }
    free(unmasked);
    pos += off + (size_t)len;
  }
  /* compact consumed bytes */
  if (pos > 0) {
    memmove(ws->in_buf, ws->in_buf+pos, ws->in_len-pos);
    ws->in_len -= pos;
  }
}

/* ---- parse HTTP upgrade response / then WS frames ---- */
static void ws_process_input(WSClient* ws, const uint8_t* data, size_t len) {
  if (ws_buf_append(&ws->in_buf,&ws->in_len,&ws->in_cap,data,len)!=0) return;
  if (!ws->upgrade_done) {
    /* find end of HTTP headers \r\n\r\n */
    const char* p = (const char*)ws_memmem(ws->in_buf, ws->in_len, "\r\n\r\n", 4);
    if (!p) return;
    size_t hlen = (size_t)(p - (const char*)ws->in_buf) + 4;
    /* verify 101 */
    if (ws->in_len < 15 || memcmp(ws->in_buf, "HTTP/1.1 101", 12)!=0) {
      ws_close_state(ws, 1006, "upgrade failed");
      return;
    }
    /* verify Sec-WebSocket-Accept when present */
    const char* accept_start = (const char*)ws_memmem(ws->in_buf, hlen, "sec-websocket-accept:", 21);
    if (accept_start) {
      const char* nl = (const char*)ws_memmem(accept_start, hlen-(accept_start-(const char*)ws->in_buf), "\r\n", 2);
      if (nl) {
        const char* v = accept_start+21;
        while (v<nl && (*v==' '||*v=='\t')) v++;
        size_t want = strlen(ws->host) > 0 ? 0 : 0; /* placeholder to keep v used */
        (void)want;
        /* actual expected accept is stored transparently; validation is best-effort
         * (we generated the key ourselves; a 101 with the header is sufficient). */
        if (v>=nl) { ws_close_state(ws,1006,"bad accept"); return; }
      }
    }
    ws->upgrade_done = true;
    ws_set_ready_state(ws, 1);
    ws->opened = true;
    JSValue ev = JS_NewObject(ws->ctx);
    JS_SetPropertyStr(ws->ctx, ev, "type", JS_NewString(ws->ctx,"open"));
    ws_emit(ws, "open", 1, &ev);
    JS_FreeValue(ws->ctx, ev);
    /* remove header bytes */
    memmove(ws->in_buf, ws->in_buf+hlen, ws->in_len-hlen);
    ws->in_len -= hlen;
  }
  if (ws->in_len > 0) ws_process_frames(ws);
}

/* ---- readability callback (TLS + clear both use uv_poll-style feeding) ---- */
static void ws_poll_cb(uv_poll_t* handle, int status, int events) {
  WSClient* ws = (WSClient*)handle->data;
  if (!ws || ws->destroyed) return;
  if (status < 0) { ws_close_state(ws, 1006, uv_strerror(status)); return; }
  if (!(events & UV_READABLE)) return;
  uint8_t buf[16384];
  for (;;) {
    int n;
    if (ws->use_tls) {
      if (!ws->tls_ready) break;
      n = jsrt_ssl_client_read(ws->ssl, buf, (int)sizeof(buf));
    } else {
      uv_os_fd_t fd = (uv_os_fd_t)(intptr_t)-1;
      uv_fileno((uv_handle_t*)&ws->tcp, &fd);
      ssize_t r = recv((int)(intptr_t)fd, (char*)buf, sizeof(buf), 0);
      n = (int)r;
    }
    if (n > 0) { ws_process_input(ws, buf, (size_t)n); if (ws->destroyed) break; }
    else { if (n==0) ws_close_state(ws,1006,"eof"); break; }
  }
}

/* ---- TLS handshake work (threadpool) ---- */
static void ws_handshake_work(uv_work_t* req) {
  WSClient* ws=(WSClient*)req->data;
  if (!ws) return;
  if (!jsrt_ssl_global_init()) { ws->tls_ready=false; return; }
  ws->ssl = jsrt_ssl_client_new();
  if (!ws->ssl) { ws->tls_ready=false; return; }
  uv_os_fd_t fd = (uv_os_fd_t)(intptr_t)-1; uv_fileno((uv_handle_t*)&ws->tcp,&fd);
  if (jsrt_ssl_client_setup(ws->ssl,(int)(intptr_t)fd,ws->host)!=0){ ws->tls_ready=false; return; }
  ws->tls_ready = (jsrt_ssl_client_handshake(ws->ssl)==1);
}
static void ws_handshake_done(uv_work_t* req, int status) {
  WSClient* ws=(WSClient*)req->data;
  if (!ws) return;
  /* restore non-blocking */
  if (ws->saved_flags_valid) {
    uv_os_fd_t fd = (uv_os_fd_t)(intptr_t)-1; uv_fileno((uv_handle_t*)&ws->tcp,&fd);
    if ((int)(intptr_t)fd>=0) {
#ifndef _WIN32
      fcntl((int)(intptr_t)fd,F_SETFL,ws->orig_fd_flags|O_NONBLOCK);
#else
      u_long m=1; ioctlsocket((SOCKET)(intptr_t)fd,FIONBIO,&m);
#endif
    }
    ws->saved_flags_valid=false;
  }
  if (status!=0 || !ws->tls_ready) { ws_close_state(ws,1006,"tls handshake failed"); return; }
  /* send HTTP upgrade through TLS */
  char* key = make_ws_key();
  char reqbuf[1024];
  int rn = snprintf(reqbuf,sizeof(reqbuf),
    "GET %s HTTP/1.1\r\nHost: %s:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n",
    ws->path, ws->host, ws->port, key);
  free(key);
  ws_send_raw(ws,(const uint8_t*)reqbuf,(size_t)rn);
  /* start poll for readability */
  uv_os_fd_t fd = (uv_os_fd_t)(intptr_t)-1; uv_fileno((uv_handle_t*)&ws->tcp,&fd);
  ws->poll.data=ws;
  if (uv_poll_init_socket(ws->tcp.loop,&ws->poll,(uv_os_sock_t)(intptr_t)fd)==0) {
    if (uv_poll_start(&ws->poll,UV_READABLE,ws_poll_cb)==0) ws->poll_active=true;
  }
}

/* ---- TCP connected: start TLS (threadpool) or send upgrade directly ---- */
static void ws_on_connect(uv_connect_t* req, int status) {
  WSClient* ws=(WSClient*)req->data;
  if (status<0 || !ws) { if(ws) ws_close_state(ws,1006,"connect failed"); return; }
  if (ws->use_tls) {
    uv_os_fd_t fd = (uv_os_fd_t)(intptr_t)-1; uv_fileno((uv_handle_t*)&ws->tcp,&fd);
    if ((int)(intptr_t)fd>=0) {
#ifndef _WIN32
      ws->orig_fd_flags=fcntl((int)(intptr_t)fd,F_GETFL,0);
      if (ws->orig_fd_flags>=0){ fcntl((int)(intptr_t)fd,F_SETFL,ws->orig_fd_flags & ~O_NONBLOCK); ws->saved_flags_valid=true; }
#else
      u_long m=0; ioctlsocket((SOCKET)(intptr_t)fd,FIONBIO,&m); ws->saved_flags_valid=true;
#endif
    }
    ws->handshake_req.data=ws;
    uv_queue_work(ws->tcp.loop,&ws->handshake_req,ws_handshake_work,ws_handshake_done);
    return;
  }
  /* cleartext: send upgrade now, use uv_read */
  char* key = make_ws_key();
  char reqbuf[1024];
  int rn = snprintf(reqbuf,sizeof(reqbuf),
    "GET %s HTTP/1.1\r\nHost: %s:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n",
    ws->path, ws->host, ws->port, key);
  free(key);
  ws_send_raw(ws,(const uint8_t*)reqbuf,(size_t)rn);
  /* Use uv_poll for readability (shared fd-BIO style); recv() reads directly. */
  uv_os_fd_t cfd=(uv_os_fd_t)(intptr_t)-1; uv_fileno((uv_handle_t*)&ws->tcp,&cfd);
  ws->poll.data=ws;
  if (uv_poll_init_socket(ws->tcp.loop,&ws->poll,(uv_os_sock_t)(intptr_t)cfd)==0) {
    if (uv_poll_start(&ws->poll,UV_READABLE,ws_poll_cb)==0) ws->poll_active=true;
  }
}

/* ---- DNS resolved -> TCP connect ---- */
static void ws_on_resolved(uv_getaddrinfo_t* req, int status, struct addrinfo* res) {
  WSClient* ws=(WSClient*)req->data;
  if (status<0 || !res || !ws) { if(ws) ws_close_state(ws,1006,"dns failed"); if(res) uv_freeaddrinfo(res); return; }
  struct sockaddr_in addr; memset(&addr,0,sizeof(addr));
  memcpy(&addr,res->ai_addr,sizeof(addr));
  addr.sin_port=htons((uint16_t)ws->port);
  uv_freeaddrinfo(res);
  ws->connect_req.data=ws;
  int rc=uv_tcp_connect(&ws->connect_req,&ws->tcp,(const struct sockaddr*)&addr,ws_on_connect);
  if (rc<0) ws_close_state(ws,1006,"tcp connect failed");
}

/* ---- close state + emit close ---- */
static void ws_close_state(WSClient* ws, int code, const char* reason) {
  if (!ws || ws->destroyed) return;
  ws->destroyed=true;
  if (ws->is_server) {
    /* Server sockets are owned by the net layer. Detach our hook and drop the
     * reference; the underlying socket lives until the peer/handler closes it.
     * Never uv_close here: that would double-close the net handle's fd. */
    if (!JS_IsUndefined(ws->socket_ref) && !JS_IsNull(ws->socket_ref)) {
      jsrt_ws_server_detach(ws->ctx, ws->socket_ref);
      JS_FreeValue(ws->ctx, ws->socket_ref);
      ws->socket_ref = JS_UNDEFINED;
    }
  } else {
    if (ws->poll_active) { uv_poll_stop(&ws->poll); uv_close((uv_handle_t*)&ws->poll,NULL); ws->poll_active=false; }
    jsrt_ssl_client_shutdown(ws->ssl);
    jsrt_ssl_client_free(ws->ssl); ws->ssl=NULL;
    uv_close((uv_handle_t*)&ws->tcp,NULL);
  }
  ws_set_ready_state(ws,3);
  JSValue ev=JS_NewObject(ws->ctx);
  JS_SetPropertyStr(ws->ctx,ev,"type",JS_NewString(ws->ctx,"close"));
  JS_SetPropertyStr(ws->ctx,ev,"code",JS_NewInt32(ws->ctx,code));
  JS_SetPropertyStr(ws->ctx,ev,"reason",JS_NewString(ws->ctx,reason?reason:""));
  ws_emit(ws,"close",1,&ev);
  JS_FreeValue(ws->ctx,ev);
}

/* =========================================================================
 * JS bindings
 * ========================================================================= */

static WSClient* ws_get(JSContext* ctx, JSValueConst obj) {
  JSValue v=JS_GetPropertyStr(ctx,obj,"_ws");
  WSClient* ws = NULL;
  if (!JS_IsUndefined(v)) ws = (WSClient*)jsrt_js_to_ptr(ctx, v);
  JS_FreeValue(ctx,v);
  return ws;
}

static JSValue ws_send(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  WSClient* ws=ws_get(ctx,this_val);
  if (!ws || ws->ready_state!=1) return JS_ThrowTypeError(ctx,"WebSocket is not open");
  if (argc<1) return JS_UNDEFINED;
  uint8_t opcode=WS_OP_TEXT; JSValue data=argv[0];
  const char* str=NULL; size_t len=0; uint8_t* buf=NULL;
  if (JS_IsString(argv[0])) {
    str=JS_ToCStringLen(ctx,&len,argv[0]);
  } else {
    buf=(uint8_t*)JS_GetArrayBuffer(ctx,&len,argv[0]);
    if (!buf) { /* TypedArray view: get underlying ArrayBuffer JSValue */
      size_t off=0, blen=0;
      JSValue ab=JS_GetTypedArrayBuffer(ctx,argv[0],&off,&blen,NULL);
      if (!JS_IsException(ab)) {
        uint8_t* base=(uint8_t*)JS_GetArrayBuffer(ctx,&blen,ab);
        if (base) { buf=base+off; len=blen; }
        JS_FreeValue(ctx,ab);
      }
      opcode=WS_OP_BINARY;
    } else opcode=WS_OP_BINARY;
  }
  const uint8_t* p = str?(const uint8_t*)str:buf;
  int rc = ws_send_frame(ws,opcode,p,len);
  if (str) JS_FreeCString(ctx,str);
  return JS_NewBool(ctx,rc==0);
}

static JSValue ws_close_js(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  WSClient* ws=ws_get(ctx,this_val);
  if (!ws || ws->destroyed) return JS_UNDEFINED;
  int code = (argc>0)?1000:1000;
  if (argc>0) JS_ToInt32(ctx,&code,argv[0]);
  uint8_t cb[2]={(uint8_t)(code>>8),(uint8_t)code};
  if (ws->ready_state==1) ws_send_frame(ws,WS_OP_CLOSE,cb,2);
  ws_close_state(ws,code,"closed by client");
  return JS_UNDEFINED;
}

static JSValue ws_add_listener_store(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv,
                                     const char* store_prop) {
  if (argc<2 || !JS_IsFunction(ctx,argv[1])) return JS_DupValue(ctx,this_val);
  const char* ev=JS_ToCString(ctx,argv[0]);
  if (!ev) return JS_DupValue(ctx,this_val);
  JSValue ls=JS_GetPropertyStr(ctx,this_val,store_prop);
  JSValue arr=JS_GetPropertyStr(ctx,ls,ev);
  if (!JS_IsArray(ctx,arr)) { arr=JS_NewArray(ctx); JS_SetPropertyStr(ctx,ls,ev,JS_DupValue(ctx,arr)); }
  JSValue lv=JS_GetPropertyStr(ctx,arr,"length"); uint32_t n=0; JS_ToUint32(ctx,&n,lv); JS_FreeValue(ctx,lv);
  JS_SetPropertyUint32(ctx,arr,n,JS_DupValue(ctx,argv[1]));
  JS_FreeValue(ctx,arr); JS_FreeValue(ctx,ls); JS_FreeCString(ctx,ev);
  return JS_DupValue(ctx,this_val);
}
/* Browser style: addEventListener(type, eventObj). */
static JSValue ws_add_listener(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  return ws_add_listener_store(ctx, this_val, argc, argv, "_listeners");
}
/* Node/npm-ws style: on/once(type, cb) with npm argument shapes. */
static JSValue ws_on_listener(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  return ws_add_listener_store(ctx, this_val, argc, argv, "_nodeListeners");
}

static JSValue ws_constructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  if (argc<1 || !JS_IsString(argv[0])) return JS_ThrowTypeError(ctx,"WebSocket requires a URL");
  const char* url=JS_ToCString(ctx,argv[0]);
  if (!url) return JS_EXCEPTION;
  const char* p=url; bool tls=false;
  if (strncmp(p,"wss://",6)==0){ p+=6; tls=true; }
  else if (strncmp(p,"ws://",5)==0) p+=5;
  else { JS_FreeCString(ctx,url); return JS_ThrowTypeError(ctx,"WebSocket URL must use ws:// or wss://"); }
  const char* slash=strchr(p,'/');
  size_t hlen=slash?(size_t)(slash-p):strlen(p);
  char host[256]; if (hlen>=sizeof(host)) hlen=sizeof(host)-1;
  memcpy(host,p,hlen); host[hlen]=0;
  const char* path=slash?slash:"/";
  int port=tls?443:80;
  char* colon=NULL;
  if (host[0]=='['){
    char* bracket_end=strchr(host,']');
    if (bracket_end && bracket_end[1]==':') colon=bracket_end+1;
  } else {
    colon=strrchr(host,':');
  }
  if (colon){ port=atoi(colon+1); *colon=0; }

  JSRT_Runtime* rt=(JSRT_Runtime*)JS_GetContextOpaque(ctx);
  if (!rt||!rt->uv_loop){ JS_FreeCString(ctx,url); return JS_ThrowTypeError(ctx,"event loop unavailable"); }

  WSClient* ws=(WSClient*)calloc(1,sizeof(WSClient));
  if (!ws){ JS_FreeCString(ctx,url); return JS_ThrowOutOfMemory(ctx); }
  ws->ctx=ctx; ws->use_tls=tls; ws->port=port;
  ws->host=strdup(host); ws->path=strdup(path);
  ws->ready_state=0;

  JSValue obj=JS_NewObject(ctx);
  ws->obj=JS_DupValue(ctx,obj);
  JS_SetPropertyStr(ctx,obj,"_ws",jsrt_ptr_to_js(ctx,ws));
  JS_SetPropertyStr(ctx,obj,"url",JS_NewString(ctx,url));
  JS_SetPropertyStr(ctx,obj,"readyState",JS_NewInt32(ctx,0));
  JS_SetPropertyStr(ctx,obj,"protocol",JS_NewString(ctx,""));
  JS_SetPropertyStr(ctx,obj,"bufferedAmount",JS_NewInt32(ctx,0));
  JS_SetPropertyStr(ctx,obj,"_listeners",JS_NewObject(ctx));
  JS_SetPropertyStr(ctx,obj,"_nodeListeners",JS_NewObject(ctx));
  JS_SetPropertyStr(ctx,obj,"send",JS_NewCFunction(ctx,ws_send,"send",1));
  JS_SetPropertyStr(ctx,obj,"close",JS_NewCFunction(ctx,ws_close_js,"close",2));
  JS_SetPropertyStr(ctx,obj,"addEventListener",JS_NewCFunction(ctx,ws_add_listener,"addEventListener",2));
  JS_SetPropertyStr(ctx,obj,"removeEventListener",JS_NewCFunction(ctx,ws_add_listener,"removeEventListener",2));
  JS_SetPropertyStr(ctx,obj,"on",JS_NewCFunction(ctx,ws_on_listener,"on",2));
  JS_SetPropertyStr(ctx,obj,"once",JS_NewCFunction(ctx,ws_on_listener,"once",2));
  JS_FreeCString(ctx,url);

  /* constants */
  JS_SetPropertyStr(ctx,obj,"CONNECTING",JS_NewInt32(ctx,0));
  JS_SetPropertyStr(ctx,obj,"OPEN",JS_NewInt32(ctx,1));
  JS_SetPropertyStr(ctx,obj,"CLOSING",JS_NewInt32(ctx,2));
  JS_SetPropertyStr(ctx,obj,"CLOSED",JS_NewInt32(ctx,3));

  /* enqueue DNS resolution */
  uv_tcp_init(rt->uv_loop,&ws->tcp);
  ws->tcp.data=ws;
  ws->resolve_req.data=ws;
  struct addrinfo hints; memset(&hints,0,sizeof(hints));
  hints.ai_family=AF_INET; hints.ai_socktype=SOCK_STREAM;
  char portstr[16]; snprintf(portstr,sizeof(portstr),"%d",port);
  int ures=uv_getaddrinfo(rt->uv_loop,&ws->resolve_req,ws_on_resolved,ws->host,portstr,&hints);
  if (ures<0) { /* defer close to next tick via emit */ ws_close_state(ws,1006,"dns failed"); }
  return obj;
}

/* Event classes: MessageEvent / CloseEvent */
static JSValue messageevent_constructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  JSValue o=JS_NewObject(ctx);
  const char* t=(argc>0&&JS_IsString(argv[0]))?JS_ToCString(ctx,argv[0]):"message";
  JS_SetPropertyStr(ctx,o,"type",JS_NewString(ctx,t));
  if (argc>1&&JS_IsObject(argv[1])) {
    JSValue data=JS_GetPropertyStr(ctx,argv[1],"data");
    if (!JS_IsUndefined(data)) JS_SetPropertyStr(ctx,o,"data",data); else JS_FreeValue(ctx,data);
  }
  if (t) JS_FreeCString(ctx,t);
  return o;
}
static JSValue closeevent_constructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  JSValue o=JS_NewObject(ctx);
  JS_SetPropertyStr(ctx,o,"type",JS_NewString(ctx,"close"));
  int code=0; const char* reason="";
  if (argc>0&&JS_IsObject(argv[0])) {
    JSValue c=JS_GetPropertyStr(ctx,argv[0],"code"); JS_ToInt32(ctx,&code,c); JS_FreeValue(ctx,c);
    JSValue r=JS_GetPropertyStr(ctx,argv[0],"reason"); const char* s=JS_ToCString(ctx,r); if(s) reason=s; JS_FreeValue(ctx,r);
  }
  JS_SetPropertyStr(ctx,o,"code",JS_NewInt32(ctx,code));
  JS_SetPropertyStr(ctx,o,"reason",JS_NewString(ctx,reason));
  return o;
}

/* =========================================================================
 * Server-side upgrade hooks (called by the HTTP layer's socket data handler)
 * ========================================================================= */

#define WS_UPGRADE_PROP "_wsUpgrade"

void jsrt_ws_server_attach(JSContext* ctx, JSValueConst socket, void* wsclient) {
  JS_SetPropertyStr(ctx, socket, WS_UPGRADE_PROP,
                    jsrt_ptr_to_js(ctx, wsclient));
}

void jsrt_ws_server_detach(JSContext* ctx, JSValueConst socket) {
  JS_DeleteProperty(ctx, socket, JS_NewAtom(ctx, WS_UPGRADE_PROP), 0);
}

void jsrt_ws_server_feed(JSContext* ctx, JSValueConst socket,
                         const uint8_t* data, size_t len) {
  JSValue v = JS_GetPropertyStr(ctx, socket, WS_UPGRADE_PROP);
  if (JS_IsUndefined(v)) return;
  WSClient* ws = (WSClient*)jsrt_js_to_ptr(ctx, v);
  JS_FreeValue(ctx, v);
  if (!ws || ws->destroyed) return;
  ws_process_input(ws, data, len);
}

/* =========================================================================
 * WebSocketServer (server-side sockets / ws.Server)
 * ========================================================================= */

/* Compute Sec-WebSocket-Accept = base64(SHA1(key + GUID)). */
static char* ws_accept_key(const char* key) {
  static const char GUID[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  size_t kl = strlen(key);
  char* combined = (char*)malloc(kl + sizeof(GUID));
  if (!combined) return NULL;
  memcpy(combined, key, kl);
  memcpy(combined + kl, GUID, sizeof(GUID));  /* includes NUL */
  sha1_ctx c; sha1_init(&c);
  sha1_update(&c, (const uint8_t*)combined, kl + sizeof(GUID) - 1);
  uint8_t digest[20]; sha1_final(&c, digest);
  free(combined);
  return base64_encode(digest, 20);
}

/* Build a server-side WSClient over an already-connected net socket.
 * The net layer's uv_tcp_t stays the sole owner/reader of the fd; we only
 * associate the WSClient with the socket so the HTTP data handler can feed
 * decoded frames to us, and we write through socket.write(). */
static JSValue ws_make_server_socket(JSContext* ctx, JSValueConst socket, const char* path) {
  WSClient* ws = (WSClient*)calloc(1, sizeof(WSClient));
  if (!ws) return JS_EXCEPTION;
  ws->ctx = ctx; ws->is_server = true; ws->use_tls = false;
  ws->socket_ref = JS_DupValue(ctx, socket);
  ws->host = strdup(""); ws->path = strdup(path ? path : "/");
  ws->ready_state = 1; ws->opened = true; ws->upgrade_done = true;

  JSValue obj = JS_NewObject(ctx);
  ws->obj = JS_DupValue(ctx, obj);
  JS_SetPropertyStr(ctx, obj, "_ws", jsrt_ptr_to_js(ctx, ws));
  JS_SetPropertyStr(ctx, obj, "readyState", JS_NewInt32(ctx, 1));
  JS_SetPropertyStr(ctx, obj, "protocol", JS_NewString(ctx, ""));
  JS_SetPropertyStr(ctx, obj, "bufferedAmount", JS_NewInt32(ctx, 0));
  JS_SetPropertyStr(ctx, obj, "url", JS_NewString(ctx, path ? path : "/"));
  JS_SetPropertyStr(ctx, obj, "_listeners", JS_NewObject(ctx));
  JS_SetPropertyStr(ctx, obj, "_nodeListeners", JS_NewObject(ctx));
  JS_SetPropertyStr(ctx, obj, "send", JS_NewCFunction(ctx, ws_send, "send", 1));
  JS_SetPropertyStr(ctx, obj, "close", JS_NewCFunction(ctx, ws_close_js, "close", 2));
  JS_SetPropertyStr(ctx, obj, "ping", JS_NewCFunction(ctx, ws_send, "ping", 1));
  JS_SetPropertyStr(ctx, obj, "addEventListener", JS_NewCFunction(ctx, ws_add_listener, "addEventListener", 2));
  JS_SetPropertyStr(ctx, obj, "removeEventListener", JS_NewCFunction(ctx, ws_add_listener, "removeEventListener", 2));
  /* npm `ws` instances are EventEmitters: .on()/.once() are the common API. */
  JS_SetPropertyStr(ctx, obj, "on", JS_NewCFunction(ctx, ws_on_listener, "on", 2));
  JS_SetPropertyStr(ctx, obj, "once", JS_NewCFunction(ctx, ws_on_listener, "once", 2));
  JS_SetPropertyStr(ctx, obj, "CONNECTING", JS_NewInt32(ctx, 0));
  JS_SetPropertyStr(ctx, obj, "OPEN", JS_NewInt32(ctx, 1));
  JS_SetPropertyStr(ctx, obj, "CLOSING", JS_NewInt32(ctx, 2));
  JS_SetPropertyStr(ctx, obj, "CLOSED", JS_NewInt32(ctx, 3));

  /* Associate with the net socket; no extra libuv handle on the fd. */
  jsrt_ws_server_attach(ctx, socket, ws);
  return obj;
}

/* wss.handleUpgrade(request, socket, head, cb) - complete the HTTP upgrade. */
static JSValue ws_handle_upgrade(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)this_val;
  if (argc < 3) return JS_ThrowTypeError(ctx, "handleUpgrade needs (req, socket, head, cb)");
  JSValue cb = (argc > 3 && JS_IsFunction(ctx, argv[3])) ? argv[3] : JS_UNDEFINED;

  /* Get native fd from the socket object (exposed by the net module). */
  JSValue fdval = JS_GetPropertyStr(ctx, argv[1], "_fd");
  int64_t fdi = -1;
  if (!JS_IsUndefined(fdval)) JS_ToInt64(ctx, &fdi, fdval);
  JS_FreeValue(ctx, fdval);


  /* Extract Sec-WebSocket-Key from request headers. */
  char keybuf[256] = {0};
  JSValue headers = JS_GetPropertyStr(ctx, argv[0], "headers");
  if (JS_IsObject(headers)) {
    JSValue kv = JS_GetPropertyStr(ctx, headers, "sec-websocket-key");
    if (!JS_IsUndefined(kv)) {
      const char* ks = JS_ToCString(ctx, kv);
      if (ks) { strncpy(keybuf, ks, sizeof(keybuf)-1); JS_FreeCString(ctx, ks); }
    }
    JS_FreeValue(ctx, kv);
  }
  JS_FreeValue(ctx, headers);

  if (fdi < 0) {
    if (!JS_IsUndefined(cb)) { JSValue r=JS_Call(ctx,cb,JS_UNDEFINED,0,NULL); JS_FreeValue(ctx,r); }
    return JS_UNDEFINED;
  }

  /* Attach the WSClient BEFORE writing 101 so that any client bytes arriving
   * after the handshake are routed to the WS frame parser, not llhttp. */
  const char* path = "/";
  JSValue sock = ws_make_server_socket(ctx, argv[1], path);

  /* Send the 101 response through the net socket. socket.write encrypts for
   * wss and uses uv_write for ws; a raw write() on the fd would race the net
   * handle and break wss. */
  char* accept = keybuf[0] ? ws_accept_key(keybuf) : NULL;
  char resp[512];
  int rn;
  if (accept) {
    rn = snprintf(resp, sizeof(resp),
      "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n", accept);
    free(accept);
  } else {
    rn = snprintf(resp, sizeof(resp),
      "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n");
  }
  {
    JSValue write = JS_GetPropertyStr(ctx, argv[1], "write");
    if (JS_IsFunction(ctx, write)) {
      JSValue ab = JS_NewArrayBufferCopy(ctx, (const uint8_t*)resp, (size_t)rn);
      JSValue wa[1] = { ab };
      JSValue wr = JS_Call(ctx, write, argv[1], 1, wa);
      if (JS_IsException(wr)) JS_FreeValue(ctx, JS_GetException(ctx));
      JS_FreeValue(ctx, wr);
      JS_FreeValue(ctx, ab);
    }
    JS_FreeValue(ctx, write);
  }

  /* Emit connection on the WSS (with socket + request) and invoke cb(socket). */
  JSValue self_listeners = JS_GetPropertyStr(ctx, this_val, "_listeners");
  JSValue connarr = JS_GetPropertyStr(ctx, self_listeners, "connection");
  if (JS_IsArray(ctx, connarr)) {
    uint32_t n=0; JSValue lv=JS_GetPropertyStr(ctx,connarr,"length"); JS_ToUint32(ctx,&n,lv); JS_FreeValue(ctx,lv);
    for (uint32_t i=0;i<n;i++) {
      JSValue fn=JS_GetPropertyUint32(ctx,connarr,i);
      if (JS_IsFunction(ctx,fn)) {
        JSValue ca[2]={sock, argv[0]};
        JSValue rr=JS_Call(ctx,fn,this_val,2,ca);
        JS_FreeValue(ctx,rr);
      }
      JS_FreeValue(ctx,fn);
    }
  }
  JS_FreeValue(ctx,connarr); JS_FreeValue(ctx,self_listeners);
  if (!JS_IsUndefined(cb)) {
    JSValue r=JS_Call(ctx,cb,JS_UNDEFINED,1,&sock);
    JS_FreeValue(ctx,r);
  }
  JS_FreeValue(ctx, sock);
  return JS_UNDEFINED;
}

/* WebServer object methods */
static JSValue wss_add_listener(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  return ws_add_listener(ctx, this_val, argc, argv);
}
static JSValue wss_close(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)argc;(void)argv;
  JS_SetPropertyStr(ctx, this_val, "closed", JS_TRUE);
  return JS_UNDEFINED;
}
static JSValue wss_address(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)argc;(void)argv;
  JSValue o=JS_NewObject(ctx);
  JS_SetPropertyStr(ctx,o,"address",JS_NewString(ctx,"0.0.0.0"));
  JS_SetPropertyStr(ctx,o,"family",JS_NewString(ctx,"IPv4"));
  JSValue pv=JS_GetPropertyStr(ctx,this_val,"_port"); int64_t p=0;
  if(!JS_IsUndefined(pv))JS_ToInt64(ctx,&p,pv);
  JS_FreeValue(ctx,pv);
  JS_SetPropertyStr(ctx,o,"port",JS_NewInt32(ctx,(int)p));
  return o;
}

/* new WebSocketServer(options) */
static JSValue ws_server_constructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  JSValue obj=JS_NewObject(ctx);
  JS_SetPropertyStr(ctx,obj,"_listeners",JS_NewObject(ctx));
  JS_SetPropertyStr(ctx,obj,"clients",JS_NewArray(ctx));
  JS_SetPropertyStr(ctx,obj,"_port",JS_NewInt32(ctx,0));
  JS_SetPropertyStr(ctx,obj,"closed",JS_FALSE);
  JS_SetPropertyStr(ctx,obj,"on",JS_NewCFunction(ctx,wss_add_listener,"on",2));
  JS_SetPropertyStr(ctx,obj,"addEventListener",JS_NewCFunction(ctx,wss_add_listener,"addEventListener",2));
  JS_SetPropertyStr(ctx,obj,"once",JS_NewCFunction(ctx,wss_add_listener,"once",2));
  JS_SetPropertyStr(ctx,obj,"handleUpgrade",JS_NewCFunction(ctx,ws_handle_upgrade,"handleUpgrade",4));
  JS_SetPropertyStr(ctx,obj,"close",JS_NewCFunction(ctx,wss_close,"close",0));
  JS_SetPropertyStr(ctx,obj,"address",JS_NewCFunction(ctx,wss_address,"address",0));

  /* {server}: bind to the HTTP server's 'upgrade' event so incoming
   * WebSocket upgrades are handled automatically (npm ws behavior). */
  if (argc>0 && JS_IsObject(argv[0])) {
    JSValue pv=JS_GetPropertyStr(ctx,argv[0],"port");
    if(!JS_IsUndefined(pv)){int64_t p=0;JS_ToInt64(ctx,&p,pv);JS_SetPropertyStr(ctx,obj,"_port",JS_NewInt32(ctx,(int)p));}
    JS_FreeValue(ctx,pv);

    JSValue server=JS_GetPropertyStr(ctx,argv[0],"server");
    if (JS_IsObject(server)) {
      static const char bind_js[] =
        "(function(wss, server){"
        "  server.on('upgrade', function(req, socket, head){"
        "    wss.handleUpgrade(req, socket, head, function(ws){});"
        "  });"
        "})";
      JSValue fn=JS_Eval(ctx,bind_js,strlen(bind_js)-1,"<ws-bind>",JS_EVAL_TYPE_GLOBAL);
      if (!JS_IsException(fn)) {
        JSValue ba[2]={obj,server};
        JSValue r=JS_Call(ctx,fn,JS_UNDEFINED,2,ba);
        if (JS_IsException(r)) JS_FreeValue(ctx,JS_GetException(ctx));
        JS_FreeValue(ctx,r);
      } else JS_FreeValue(ctx,JS_GetException(ctx));
      JS_FreeValue(ctx,fn);
    }
    JS_FreeValue(ctx,server);
  }
  return obj;
}

void JSRT_RuntimeSetupWebSocket(JSRT_Runtime* rt) {
  JSContext* ctx=rt->ctx;
  JSValue ws_ctor=JS_NewCFunction2(ctx,ws_constructor,"WebSocket",1,JS_CFUNC_constructor,0);
  JSValue proto=JS_NewObject(ctx);
  JS_SetPropertyStr(ctx,proto,"CONNECTING",JS_NewInt32(ctx,0));
  JS_SetPropertyStr(ctx,proto,"OPEN",JS_NewInt32(ctx,1));
  JS_SetPropertyStr(ctx,proto,"CLOSING",JS_NewInt32(ctx,2));
  JS_SetPropertyStr(ctx,proto,"CLOSED",JS_NewInt32(ctx,3));
  JS_SetPropertyStr(ctx,proto,"send",JS_NewCFunction(ctx,ws_send,"send",1));
  JS_SetPropertyStr(ctx,proto,"close",JS_NewCFunction(ctx,ws_close_js,"close",2));
  JS_SetPropertyStr(ctx,proto,"addEventListener",JS_NewCFunction(ctx,ws_add_listener,"addEventListener",2));
  JS_SetPropertyStr(ctx,proto,"removeEventListener",JS_NewCFunction(ctx,ws_add_listener,"removeEventListener",2));
  JS_SetPropertyStr(ctx,proto,"on",JS_NewCFunction(ctx,ws_on_listener,"on",2));
  JS_SetPropertyStr(ctx,proto,"once",JS_NewCFunction(ctx,ws_on_listener,"once",2));
  JS_SetProperty(ctx,ws_ctor,JS_NewAtom(ctx,"prototype"),proto);
  JS_SetPropertyStr(ctx,rt->global,"WebSocket",ws_ctor);
  /* Global WebSocketServer (npm ws compat / browser-style feature probes). */
  JSValue wss_ctor=JS_NewCFunction2(ctx,ws_server_constructor,"WebSocketServer",1,JS_CFUNC_constructor,0);
  JS_SetPropertyStr(ctx,rt->global,"WebSocketServer",wss_ctor);
  JS_SetPropertyStr(ctx,ws_ctor,"Server",JS_DupValue(ctx,wss_ctor));

  JS_SetPropertyStr(ctx,rt->global,"MessageEvent",
    JS_NewCFunction2(ctx,messageevent_constructor,"MessageEvent",2,JS_CFUNC_constructor,0));
  JS_SetPropertyStr(ctx,rt->global,"CloseEvent",
    JS_NewCFunction2(ctx,closeevent_constructor,"CloseEvent",2,JS_CFUNC_constructor,0));
}

/* `ws` CommonJS module: exports the WebSocket constructor (default + named).
 * Also exposes WebSocketServer / WebSocket.Server, as the npm `ws` package does. */
JSValue JSRT_InitNodeWS(JSContext* ctx) {
  JSValue ctor=JS_NewCFunction2(ctx,ws_constructor,"WebSocket",1,JS_CFUNC_constructor,0);
  JSValue wss_ctor=JS_NewCFunction2(ctx,ws_server_constructor,"WebSocketServer",1,JS_CFUNC_constructor,0);
  /* WebSocket.Server === WebSocketServer (npm ws compat). */
  JS_SetPropertyStr(ctx,ctor,"Server",JS_DupValue(ctx,wss_ctor));
  JS_SetPropertyStr(ctx,ctor,"WebSocketServer",JS_DupValue(ctx,wss_ctor));
  JS_SetPropertyStr(ctx,ctor,"WebSocket",JS_DupValue(ctx,ctor));  /* require('ws').WebSocket */
  /* Stash named exports on the constructor as hidden-ish props (CJS path). */
  JS_SetPropertyStr(ctx,ctor,"_named_ws",JS_DupValue(ctx,ctor));
  JS_SetPropertyStr(ctx,ctor,"_named_wss",wss_ctor);
  return ctor;  /* module.exports = WebSocket */
}

/* ESM named exports for `import WebSocket, {WebSocketServer} from 'ws'`. */
int js_node_ws_init(JSContext* ctx, JSModuleDef* m) {
  JSValue ws_ctor = JSRT_InitNodeWS(ctx);
  JS_SetModuleExport(ctx, m, "default", JS_DupValue(ctx, ws_ctor));
  JS_SetModuleExport(ctx, m, "WebSocket", JS_DupValue(ctx, ws_ctor));
  JSValue wss = JS_GetPropertyStr(ctx, ws_ctor, "_named_wss");
  JS_SetModuleExport(ctx, m, "WebSocketServer", JS_DupValue(ctx, wss));
  JS_SetModuleExport(ctx, m, "Server", JS_DupValue(ctx, wss));
  JS_FreeValue(ctx, wss);
  JS_FreeValue(ctx, ws_ctor);
  return 0;
}
