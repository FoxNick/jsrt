/*
 * dns_resolve.c - Full DNS record resolution (MX/TXT/SRV/CNAME/NS/SOA/PTR/
 * NAPTR/CAA/A/AAAA/ANY) via a minimal DNS wire-protocol client.
 *
 * Design goals (match Node semantics + ironclad no-leak/no-crash):
 *  - Pure C, cross-platform (POSIX + Winsock), no c-ares dependency.
 *  - Blocking UDP query executed on the libuv thread pool via uv_queue_work,
 *    then the JS callback / promise is resolved on the event-loop thread.
 *  - Every allocation is owned and freed in the work cleanup / callback.
 *  - Callback form returns undefined; promise form returns a Promise.
 */

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#define JSRT_CLOSE_SOCKET closesocket
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#define JSRT_CLOSE_SOCKET close
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "dns_internal.h"

/* ---- DNS RR type codes ---- */
#define DNS_T_A      1
#define DNS_T_NS     2
#define DNS_T_CNAME  5
#define DNS_T_SOA    6
#define DNS_T_PTR    12
#define DNS_T_MX     15
#define DNS_T_TXT    16
#define DNS_T_AAAA   28
#define DNS_T_SRV    33
#define DNS_T_NAPTR  35
#define DNS_T_CAA    257
#define DNS_T_ANY    255

/* ---- wire helpers (network byte order) ---- */
static uint16_t rd16(const unsigned char* p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t rd32(const unsigned char* p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* Encode a domain name into DNS wire format (length-prefixed labels).
 * out must have >= 256 bytes. Returns number of bytes written. */
static int encode_name(const char* name, unsigned char* out, size_t outcap) {
  size_t pos = 0;
  const char* label = name;
  while (*label) {
    const char* dot = strchr(label, '.');
    size_t len = dot ? (size_t)(dot - label) : strlen(label);
    if (len > 63 || pos + len + 2 > outcap) return -1;
    out[pos++] = (unsigned char)len;
    memcpy(out + pos, label, len);
    pos += len;
    if (!dot) break;
    label = dot + 1;
  }
  out[pos++] = 0;  // root label
  return (int)pos;
}

/* Skip a (possibly compressed) name in a DNS message.
 * base = start of message, p = pointer into message, *end = output position
 * after the name. Returns pointer past name, or NULL on malformed input. */
static const unsigned char* skip_name(const unsigned char* base, const unsigned char* msg_end,
                                      const unsigned char* p, const unsigned char** end) {
  int jumped = 0;
  const unsigned char* ret = NULL;
  int guard = 0;
  for (;;) {
    if (p >= msg_end || guard++ > 128) return NULL;
    unsigned char len = *p;
    if ((len & 0xC0) == 0xC0) {
      if (p + 1 >= msg_end) return NULL;
      size_t off = ((size_t)(len & 0x3F) << 8) | p[1];
      if (!jumped) { ret = p + 2; jumped = 1; }
      if (base + off >= msg_end) return NULL;
      p = base + off;
    } else if (len == 0) {
      p += 1;
      if (!jumped) ret = p;
      break;
    } else {
      p += 1 + len;
      if (p > msg_end) return NULL;
    }
  }
  if (end) *end = jumped ? ret : p;
  return ret;
}

/* Decode a (possibly compressed) name to a dotted string into out. */
static const unsigned char* decode_name(const unsigned char* base, const unsigned char* msg_end,
                                        const unsigned char* p, char* out, size_t outcap) {
  size_t opos = 0;
  int jumped = 0;
  const unsigned char* ret = p;
  int guard = 0;
  for (;;) {
    if (p >= msg_end || guard++ > 128) break;
    unsigned char len = *p;
    if ((len & 0xC0) == 0xC0) {
      if (p + 1 >= msg_end) break;
      size_t off = ((size_t)(len & 0x3F) << 8) | p[1];
      if (!jumped) ret = p + 2;
      if (base + off >= msg_end) break;
      p = base + off;
      jumped = 1;
    } else if (len == 0) {
      p += 1;
      break;
    } else {
      if (opos + len + 1 >= outcap) break;
      memcpy(out + opos, p + 1, len);
      opos += len;
      out[opos++] = '.';
      p += 1 + len;
    }
  }
  if (opos > 0 && out[opos - 1] == '.') out[opos - 1] = '\0';
  else out[opos] = '\0';
  return ret;
}

/* ---- configurable nameserver (dns.setServers + JSRT_DNS_SERVER env) ---- */
static char g_nameserver[128] = "";   /* "ip" or "ip:port"; "" = auto from resolv.conf */
static uv_mutex_t g_ns_mutex;
static int g_ns_mutex_ready = 0;

static void ns_mutex_init(void) {
  if (!g_ns_mutex_ready) { uv_mutex_init(&g_ns_mutex); g_ns_mutex_ready = 1; }
}

void js_dns_resolve_set_server(const char* spec) {
  ns_mutex_init();
  uv_mutex_lock(&g_ns_mutex);
  if (spec && spec[0]) {
    strncpy(g_nameserver, spec, sizeof(g_nameserver) - 1);
    g_nameserver[sizeof(g_nameserver) - 1] = '\0';
  } else {
    g_nameserver[0] = '\0';
  }
  uv_mutex_unlock(&g_ns_mutex);
}

void js_dns_resolve_get_server(char* out, size_t cap) {
  ns_mutex_init();
  uv_mutex_lock(&g_ns_mutex);
  strncpy(out, g_nameserver, cap - 1);
  out[cap - 1] = '\0';
  uv_mutex_unlock(&g_ns_mutex);
}

/* ---- nameserver discovery ---- */
/* Android: bionic does not read /etc/resolv.conf and the netd client library
 * is unavailable to static binaries, so getaddrinfo can never resolve there.
 * Prefer Alibaba/Tencent public resolvers (CN-optimal), then Google. */
static const char* const PUBLIC_DNS[] = {
    "223.5.5.5",      /* AliDNS primary */
    "223.6.6.6",      /* AliDNS secondary */
    "119.29.29.29",   /* DNSPod (Tencent) primary */
    "119.28.28.28",   /* DNSPod (Tencent) secondary */
    "8.8.8.8",        /* Google fallback */
};
#define PUBLIC_DNS_COUNT (int)(sizeof(PUBLIC_DNS) / sizeof(PUBLIC_DNS[0]))

static int parse_resolv_conf(char* out, size_t outlen) {
#ifdef _WIN32
  (void)out; (void)outlen;
  return 0;  // use fallback
#else
  FILE* f = fopen("/etc/resolv.conf", "r");
  if (!f) return 0;
  char line[512];
  int found = 0;
  while (fgets(line, sizeof(line), f)) {
    char* p = line;
    while (*p == ' ' || *p == '\t') p++;
    if (strncmp(p, "nameserver", 10) == 0 && (p[10] == ' ' || p[10] == '\t')) {
      p += 11;
      while (*p == ' ' || *p == '\t') p++;
      char* q = p;
      while (*q && *q != ' ' && *q != '\t' && *q != '\n' && *q != '\r' && *q != '#') q++;
      size_t n = (size_t)(q - p);
      if (n > 0 && n < outlen && inet_pton(AF_INET, p, out) == 1) { found = 1; break; }
    }
  }
  fclose(f);
  return found;
#endif
}

/* ---- blocking DNS query (runs on uv worker thread) ---- */
typedef struct {
  char* name;
  int type;
  unsigned char* buf;
  size_t buf_len;
  int error;
} DNSQueryResult;

static void dns_query_blocking(char* hostname, int qtype, DNSQueryResult* r) {
  memset(r, 0, sizeof(*r));
  r->error = -1;

  char ns[128] = "";
  int ns_port = 53;
  js_dns_resolve_get_server(ns, sizeof(ns));
  if (ns[0]) {
    char* colon = strrchr(ns, ':');
    if (colon) {
      int p = atoi(colon + 1);
      if (p > 0 && p < 65536) ns_port = p;
      *colon = '\0';
    }
  }

  unsigned char query[512];
  memset(query, 0, sizeof(query));
  unsigned short txid = (unsigned short)(rand() & 0xffff);
  query[0] = (unsigned char)(txid >> 8); query[1] = (unsigned char)txid;
  query[2] = 0x01; query[3] = 0x00;  // RD
  query[4] = 0x00; query[5] = 0x01;  // QDCOUNT=1
  int nlen = encode_name(hostname, query + 12, sizeof(query) - 12);
  if (nlen < 0) return;
  size_t qpos = 12 + (size_t)nlen;
  query[qpos++] = (unsigned char)(qtype >> 8); query[qpos++] = (unsigned char)qtype;
  query[qpos++] = 0x00; query[qpos++] = 0x01;  // IN

#ifdef _WIN32
  WSADATA wsa; WSAStartup(MAKEWORD(2,2), &wsa);
#endif
  /* Candidate list: explicit dns.setServers/JSRT_DNS_SERVER first, then
   * resolv.conf (POSIX), then the public resolvers (Ali/Tencent first). */
  const char* candidates[8];
  int ncand = 0;
  char resolv_ns[64];
  if (ns[0]) {
    candidates[ncand++] = ns;
  } else if (parse_resolv_conf(resolv_ns, sizeof(resolv_ns))) {
    candidates[ncand++] = resolv_ns;
  }
  for (int i = 0; ncand < 8 && i < PUBLIC_DNS_COUNT; i++) {
    candidates[ncand++] = PUBLIC_DNS[i];
  }

  for (int ci = 0; ci < ncand && r->error != 0; ci++) {
    const char* server = candidates[ci];
    txid = (unsigned short)(rand() & 0xffff);
    query[0] = (unsigned char)(txid >> 8); query[1] = (unsigned char)txid;
    int fd = (int)socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return;

    struct sockaddr_in dest;
    memset(&dest, 0, sizeof(dest));
    dest.sin_family = AF_INET;
    dest.sin_port = htons((unsigned short)ns_port);
    inet_pton(AF_INET, server, &dest.sin_addr);

    struct timeval tv;
    tv.tv_sec = 2; tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv, sizeof(tv));

    if (sendto(fd, (const char*)query, (int)qpos, 0, (struct sockaddr*)&dest, sizeof(dest)) < 0) {
      JSRT_CLOSE_SOCKET(fd);
      continue;
    }

    unsigned char resp[4096];
    struct sockaddr_in from;
    socklen_t fromlen = sizeof(from);
    int got = recvfrom(fd, (char*)resp, sizeof(resp), 0, (struct sockaddr*)&from, &fromlen);
    JSRT_CLOSE_SOCKET(fd);
    if (got < 12) continue;

    unsigned short rtxid = rd16(resp);
    int rcode = resp[3] & 0x0f;
    if (rtxid != txid || rcode != 0) continue;

    r->buf = (unsigned char*)malloc((size_t)got);
    if (!r->buf) return;
    memcpy(r->buf, resp, (size_t)got);
    r->buf_len = (size_t)got;
    r->error = 0;
  }
}

/* ---- uv work request ---- */
typedef struct {
  uv_work_t work;
  JSContext* ctx;
  JSValue callback;
  JSValue promise_funcs[2];
  bool use_promise;
  int qtype;
  char* hostname;
  DNSQueryResult result;
} DNSResolveRequest;

static void resolve_cleanup(DNSResolveRequest* req) {
  JSContext* ctx = req->ctx;
  free(req->hostname);
  free(req->result.buf);
  if (req->use_promise) {
    JS_FreeValue(ctx, req->promise_funcs[0]);
    JS_FreeValue(ctx, req->promise_funcs[1]);
  } else {
    JS_FreeValue(ctx, req->callback);
  }
  js_free(ctx, req);
}

/* Convert parsed answers into a JS array, matching Node's dns.resolve* return
 * shapes. */
static JSValue answers_to_js(JSContext* ctx, DNSResolveRequest* req) {
  JSValue arr = JS_NewArray(ctx);
  if (JS_IsException(arr)) return arr;
  DNSQueryResult* r = &req->result;
  const unsigned char* base = r->buf;
  const unsigned char* p = base + 12;
  const unsigned char* end = base + r->buf_len;
  unsigned int qd = rd16(base + 4), an = rd16(base + 6);
  int idx = 0;

  /* skip question section */
  for (unsigned int i = 0; i < qd; i++) {
    const unsigned char* after;
    p = skip_name(base, end, p, &after);
    if (!p) return arr;
    p = after + 4;
    if (p > end) return arr;
  }

  for (unsigned int i = 0; i < an && p && p < end; i++) {
    const unsigned char* after;
    p = skip_name(base, end, p, &after);
    if (!p) break;
    p = after;
    if (p + 10 > end) break;
    int type = rd16(p);
    int cls = rd16(p + 2);
    uint32_t ttl = rd32(p + 4);
    int rdlen = rd16(p + 8);
    const unsigned char* rd = p + 10;
    if (rd + rdlen > end) break;

    (void)cls;
    if (type == DNS_T_A && rdlen == 4) {
      char ip[INET_ADDRSTRLEN];
      inet_ntop(AF_INET, rd, ip, sizeof(ip));
      JS_SetPropertyUint32(ctx, arr, (uint32_t)idx++, JS_NewString(ctx, ip));
    } else if (type == DNS_T_AAAA && rdlen == 16) {
      char ip[INET6_ADDRSTRLEN];
      inet_ntop(AF_INET6, rd, ip, sizeof(ip));
      JS_SetPropertyUint32(ctx, arr, (uint32_t)idx++, JS_NewString(ctx, ip));
    } else if (type == DNS_T_CNAME || type == DNS_T_NS || type == DNS_T_PTR) {
      char name[512];
      decode_name(base, end, rd, name, sizeof(name));
      JS_SetPropertyUint32(ctx, arr, (uint32_t)idx++, JS_NewString(ctx, name));
    } else if (type == DNS_T_MX && rdlen >= 2) {
      int pref = rd16(rd);
      char host[512];
      decode_name(base, end, rd + 2, host, sizeof(host));
      JSValue o = JS_NewObject(ctx);
      JS_SetPropertyStr(ctx, o, "priority", JS_NewInt32(ctx, pref));
      JS_SetPropertyStr(ctx, o, "exchange", JS_NewString(ctx, host));
      JS_SetPropertyUint32(ctx, arr, (uint32_t)idx++, o);
    } else if (type == DNS_T_SRV && rdlen >= 6) {
      int pri = rd16(rd), weight = rd16(rd + 2), port = rd16(rd + 4);
      char host[512];
      decode_name(base, end, rd + 6, host, sizeof(host));
      JSValue o = JS_NewObject(ctx);
      JS_SetPropertyStr(ctx, o, "priority", JS_NewInt32(ctx, pri));
      JS_SetPropertyStr(ctx, o, "weight", JS_NewInt32(ctx, weight));
      JS_SetPropertyStr(ctx, o, "port", JS_NewInt32(ctx, port));
      JS_SetPropertyStr(ctx, o, "name", JS_NewString(ctx, host));
      JS_SetPropertyUint32(ctx, arr, (uint32_t)idx++, o);
    } else if (type == DNS_T_TXT) {
      JSValue strings = JS_NewArray(ctx);
      const unsigned char* s = rd;
      const unsigned char* rend = rd + rdlen;
      int si = 0;
      while (s < rend) {
        int sl = *s++;
        if (sl > rend - s) sl = (int)(rend - s);
        JS_SetPropertyUint32(ctx, strings, (uint32_t)si++, JS_NewStringLen(ctx, (const char*)s, (size_t)sl));
        s += sl;
      }
      JS_SetPropertyUint32(ctx, arr, (uint32_t)idx++, strings);
    } else if (type == DNS_T_SOA && rdlen >= 4) {
      char mname[512], rname[512];
      const unsigned char* q1 = decode_name(base, end, rd, mname, sizeof(mname));
      const unsigned char* q2 = decode_name(base, end, q1, rname, sizeof(rname));
      JSValue o = JS_NewObject(ctx);
      JS_SetPropertyStr(ctx, o, "primary", JS_NewString(ctx, mname));
      JS_SetPropertyStr(ctx, o, "admin", JS_NewString(ctx, rname));
      if (q2 + 20 <= end) {
        JS_SetPropertyStr(ctx, o, "serial", JS_NewUint32(ctx, rd32(q2)));
        JS_SetPropertyStr(ctx, o, "refresh", JS_NewInt32(ctx, (int32_t)rd32(q2 + 4)));
        JS_SetPropertyStr(ctx, o, "retry", JS_NewInt32(ctx, (int32_t)rd32(q2 + 8)));
        JS_SetPropertyStr(ctx, o, "expire", JS_NewInt32(ctx, (int32_t)rd32(q2 + 12)));
        JS_SetPropertyStr(ctx, o, "ttl", JS_NewInt32(ctx, (int32_t)rd32(q2 + 16)));
      }
      JS_SetPropertyUint32(ctx, arr, (uint32_t)idx++, o);
    } else if (type == DNS_T_CAA && rdlen >= 3) {
      JSValue o = JS_NewObject(ctx);
      JS_SetPropertyStr(ctx, o, "critical", JS_NewBool(ctx, rd[0] != 0));
      JS_SetPropertyStr(ctx, o, "property", JS_NewStringLen(ctx, (const char*)(rd + 2), (size_t)rd[1]));
      int vlen = rd[1];
      if (3 + vlen <= rdlen)
        JS_SetPropertyStr(ctx, o, "value", JS_NewStringLen(ctx, (const char*)(rd + 3 + vlen), (size_t)(rdlen - 3 - vlen)));
      JS_SetPropertyUint32(ctx, arr, (uint32_t)idx++, o);
    } else if (type == DNS_T_NAPTR && rdlen >= 4) {
      char flags[256], service[256], regexp[512], replacement[512];
      const unsigned char* np = rd + 4;
      int fl = *np++; memcpy(flags, np, fl); flags[fl] = 0; np += fl;
      int sl = *np++; memcpy(service, np, sl); service[sl] = 0; np += sl;
      int rl = *np++; memcpy(regexp, np, rl); regexp[rl] = 0; np += rl;
      decode_name(base, end, np, replacement, sizeof(replacement));
      JSValue o = JS_NewObject(ctx);
      JS_SetPropertyStr(ctx, o, "order", JS_NewInt32(ctx, rd16(rd)));
      JS_SetPropertyStr(ctx, o, "preference", JS_NewInt32(ctx, rd16(rd + 2)));
      JS_SetPropertyStr(ctx, o, "flags", JS_NewString(ctx, flags));
      JS_SetPropertyStr(ctx, o, "service", JS_NewString(ctx, service));
      JS_SetPropertyStr(ctx, o, "regexp", JS_NewString(ctx, regexp));
      JS_SetPropertyStr(ctx, o, "replacement", JS_NewString(ctx, replacement));
      JS_SetPropertyUint32(ctx, arr, (uint32_t)idx++, o);
    }
    (void)ttl;
    p = rd + rdlen;
  }
  return arr;
}

static JSValue dns_resolve_error(JSContext* ctx, DNSResolveRequest* req) {
  JSValue e = JS_NewError(ctx);
  JS_SetPropertyStr(ctx, e, "code", JS_NewString(ctx, "ENOTFOUND"));
  JS_SetPropertyStr(ctx, e, "hostname", JS_NewString(ctx, req->hostname));
  JS_SetPropertyStr(ctx, e, "syscall", JS_NewString(ctx, "queryA"));
  return e;
}

/* ---- uv work callback: runs on main loop thread ---- */
static void resolve_complete(uv_work_t* work, int status) {
  DNSResolveRequest* req = (DNSResolveRequest*)work->data;
  JSContext* ctx = req->ctx;

  bool failed = !(status == 0 && req->result.error == 0);
  JSValue result = failed ? dns_resolve_error(ctx, req) : answers_to_js(ctx, req);

  if (req->use_promise) {
    JSValue cb = failed ? req->promise_funcs[1] : req->promise_funcs[0];
    JSValue ret = JS_Call(ctx, cb, JS_UNDEFINED, 1, &result);
    JS_FreeValue(ctx, ret);
  } else {
    /* JS_Call borrows its args; we own `result` exactly once. */
    JSValue err = failed ? result : JS_NULL;
    JSValue val = failed ? JS_UNDEFINED : result;
    JSValue args[2] = {err, val};
    JSValue ret = JS_Call(ctx, req->callback, JS_UNDEFINED, 2, args);
    JS_FreeValue(ctx, ret);
  }
  JS_FreeValue(ctx, result);  /* single owner release */
  resolve_cleanup(req);
}

static void resolve_worker(uv_work_t* work) {
  DNSResolveRequest* req = (DNSResolveRequest*)work->data;
  dns_query_blocking(req->hostname, req->qtype, &req->result);
}

/* ---- C entry points called from dns_module.c ---- */
JSValue js_dns_resolve_impl(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv,
                            int qtype, bool use_promise) {
  static int env_loaded = 0;
  if (!env_loaded) {
    env_loaded = 1;
    const char* env = getenv("JSRT_DNS_SERVER");
    if (env && env[0]) js_dns_resolve_set_server(env);
  }

  JSValue callback = JS_UNDEFINED;
  JSValue promise_funcs[2] = {JS_UNDEFINED, JS_UNDEFINED};
  JSValue promise = JS_UNDEFINED;

  if (argc < 1 || !JS_IsString(argv[0])) {
    return JS_ThrowTypeError(ctx, "hostname must be a string");
  }

  if (use_promise) {
    promise = JS_NewPromiseCapability(ctx, promise_funcs);
    if (JS_IsException(promise)) return promise;
  } else {
    int cb_idx = -1;
    for (int i = argc - 1; i >= 1; i--) {
      if (JS_IsFunction(ctx, argv[i])) { cb_idx = i; break; }
    }
    if (cb_idx < 0) {
      /* Node: no callback -> throws for callback API */
      return JS_ThrowTypeError(ctx, "callback required");
    }
    callback = JS_DupValue(ctx, argv[cb_idx]);
  }

  const char* host = JS_ToCString(ctx, argv[0]);
  if (!host) {
    if (use_promise) { JS_FreeValue(ctx, promise_funcs[0]); JS_FreeValue(ctx, promise_funcs[1]); JS_FreeValue(ctx, promise); }
    else JS_FreeValue(ctx, callback);
    return JS_EXCEPTION;
  }

  DNSResolveRequest* req = js_malloc(ctx, sizeof(DNSResolveRequest));
  if (!req) {
    JS_FreeCString(ctx, host);
    if (use_promise) { JS_FreeValue(ctx, promise_funcs[0]); JS_FreeValue(ctx, promise_funcs[1]); JS_FreeValue(ctx, promise); }
    else JS_FreeValue(ctx, callback);
    return JS_ThrowOutOfMemory(ctx);
  }
  memset(req, 0, sizeof(*req));
  req->ctx = ctx;
  req->qtype = qtype;
  req->hostname = strdup(host);
  req->use_promise = use_promise;
  req->callback = callback;
  req->promise_funcs[0] = promise_funcs[0];
  req->promise_funcs[1] = promise_funcs[1];
  req->work.data = req;
  JS_FreeCString(ctx, host);

  JSRT_Runtime* rt = JS_GetContextOpaque(ctx);
  if (!rt || !rt->uv_loop) {
    free(req->hostname);
    js_free(ctx, req);
    if (use_promise) { JS_FreeValue(ctx, promise_funcs[0]); JS_FreeValue(ctx, promise_funcs[1]); JS_FreeValue(ctx, promise); }
    else JS_FreeValue(ctx, callback);
    return JS_ThrowTypeError(ctx, "event loop not available");
  }
  int r = uv_queue_work(rt->uv_loop, &req->work, resolve_worker, resolve_complete);
  if (r < 0) {
    free(req->hostname);
    js_free(ctx, req);
    if (use_promise) { JS_FreeValue(ctx, promise_funcs[0]); JS_FreeValue(ctx, promise_funcs[1]); JS_FreeValue(ctx, promise); }
    else JS_FreeValue(ctx, callback);
    return JS_ThrowTypeError(ctx, "failed to queue DNS work");
  }
  return use_promise ? promise : JS_UNDEFINED;
}

/* Convenience wrappers for each record type will be registered in dns_module.c
 * via js_dns_resolve_impl with the appropriate qtype. */
