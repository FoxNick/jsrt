/*
 * dns_fallback.c - getaddrinfo-free hostname resolution fallback.
 *
 * On Android, bionic's getaddrinfo cannot work in a static binary (the netd
 * client library it needs is not loadable and bionic never reads
 * /etc/resolv.conf), so every hostname lookup fails with EAI_NONAME. This
 * module provides a blocking resolver built on the same DNS wire client used
 * by node:dns resolve*, so fetch/net/http2/dns.lookup can fall back to it
 * when uv_getaddrinfo fails or returns no usable address.
 *
 * Runs on the libuv thread pool (uv_queue_work callers), socket ops only -
 * no JS API use here.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

#ifndef _WIN32
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#endif

#include "dns_fallback.h"

/* ---- minimal wire-format client (shared logic with dns_resolve.c) ---- */
#define FB_T_A    1
#define FB_T_AAAA 28

static uint16_t fb_rd16(const unsigned char* p) { return (uint16_t)((p[0] << 8) | p[1]); }

static int fb_encode_name(const char* name, unsigned char* out, size_t outcap) {
  size_t pos = 0;
  const char* label = name;
  while (*label) {
    const char* dot = strchr(label, '.');
    size_t len = dot ? (size_t)(dot - label) : strlen(label);
    if (len == 0 || len > 63) return -1;
    if (pos + 1 + len + 1 > outcap) return -1;
    out[pos++] = (unsigned char)len;
    memcpy(out + pos, label, len);
    pos += len;
    if (!dot) break;
    label = dot + 1;
  }
  if (pos == 0) return -1;
  out[pos++] = 0;
  return (int)pos;
}

/* Skip a (possibly compressed) name; returns pointer past it or NULL. */
static const unsigned char* fb_skip_name(const unsigned char* base, const unsigned char* end,
                                         const unsigned char* p, const unsigned char** after) {
  int jumped = 0;
  const unsigned char* ret = NULL;
  int guard = 0;
  for (;;) {
    if (p >= end || guard++ > 128) return NULL;
    unsigned char len = *p;
    if ((len & 0xC0) == 0xC0) {
      if (p + 1 >= end) return NULL;
      size_t off = ((size_t)(len & 0x3F) << 8) | p[1];
      if (!jumped) { ret = p + 2; jumped = 1; }
      if (base + off >= end) return NULL;
      p = base + off;
    } else if (len == 0) {
      p += 1;
      if (!jumped) ret = p;
      break;
    } else {
      p += 1 + len;
      if (p > end) return NULL;
    }
  }
  if (after) *after = jumped ? ret : p;
  return ret;
}

/* Extract the first A/AAAA address of the requested family from a response.
 * Returns number of addresses copied into `out` (0 = none). */
static int fb_parse_answers(const unsigned char* base, size_t len, int want_aaaa,
                            char out[][INET6_ADDRSTRLEN], int outcap) {
  const unsigned char* end = base + len;
  if (len < 12) return 0;
  unsigned int qd = fb_rd16(base + 4), an = fb_rd16(base + 6);
  const unsigned char* p = base + 12;
  int found = 0;

  for (unsigned int i = 0; i < qd && p; i++) {
    const unsigned char* after;
    p = fb_skip_name(base, end, p, &after);
    if (!p || after + 4 > end) return 0;
    p = after + 4;
  }

  for (unsigned int i = 0; i < an && p && p < end && found < outcap; i++) {
    const unsigned char* after;
    p = fb_skip_name(base, end, p, &after);
    if (!p) break;
    p = after;
    if (p + 10 > end) break;
    int type = fb_rd16(p);
    int rdlen = fb_rd16(p + 8);
    const unsigned char* rd = p + 10;
    if (rd + rdlen > end) break;

    if (type == FB_T_A && !want_aaaa && rdlen == 4) {
      if (!inet_ntop(AF_INET, rd, out[found], INET6_ADDRSTRLEN)) break;
      found++;
    } else if (type == FB_T_AAAA && want_aaaa && rdlen == 16) {
      if (!inet_ntop(AF_INET6, rd, out[found], INET6_ADDRSTRLEN)) break;
      found++;
    }
    /* Skip CNAME chains: keep scanning remaining answers for address RRs. */
    p = rd + rdlen;
  }
  return found;
}

/* One UDP query against `server`; returns response bytes or NULL. */
static unsigned char* fb_query(const char* server, const char* hostname, int qtype, size_t* len_out) {
  unsigned char query[512];
  memset(query, 0, sizeof(query));
  unsigned short txid = (unsigned short)(rand() & 0xffff);
  query[0] = (unsigned char)(txid >> 8); query[1] = (unsigned char)txid;
  query[2] = 0x01; query[3] = 0x00;  // RD
  query[4] = 0x00; query[5] = 0x01;  // QDCOUNT=1
  int nlen = fb_encode_name(hostname, query + 12, sizeof(query) - 12);
  if (nlen < 0) return NULL;
  size_t qpos = 12 + (size_t)nlen;
  query[qpos++] = (unsigned char)(qtype >> 8); query[qpos++] = (unsigned char)qtype;
  query[qpos++] = 0x00; query[qpos++] = 0x01;  // IN

  int fd = (int)socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (fd < 0) return NULL;

  struct sockaddr_in dest;
  memset(&dest, 0, sizeof(dest));
  dest.sin_family = AF_INET;
  dest.sin_port = htons(53);
  if (inet_pton(AF_INET, server, &dest.sin_addr) != 1) {
    close(fd);
    return NULL;
  }

  struct timeval tv;
  tv.tv_sec = 2; tv.tv_usec = 0;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv, sizeof(tv));

  if (sendto(fd, (const char*)query, (int)qpos, 0, (struct sockaddr*)&dest, sizeof(dest)) < 0) {
    close(fd);
    return NULL;
  }

  unsigned char resp[4096];
  struct sockaddr_in from;
  socklen_t fromlen = sizeof(from);
  int got = (int)recvfrom(fd, (char*)resp, sizeof(resp), 0, (struct sockaddr*)&from, &fromlen);
  close(fd);
  if (got < 12) return NULL;

  unsigned short rtxid = fb_rd16(resp);
  int rcode = resp[3] & 0x0f;
  if (rtxid != txid || rcode != 0) return NULL;

  unsigned char* buf = (unsigned char*)malloc((size_t)got);
  if (!buf) return NULL;
  memcpy(buf, resp, (size_t)got);
  *len_out = (size_t)got;
  return buf;
}

int jsrt_dns_resolve_addrs(const char* hostname, int family, char out[][INET6_ADDRSTRLEN], int outcap) {
  if (!hostname || !hostname[0] || !out || outcap <= 0) return 0;
  int want_aaaa = (family == AF_INET6);
  int found = 0;

  for (int i = 0; i < (int)(sizeof(jsrt_public_dns_servers) / sizeof(jsrt_public_dns_servers[0])) &&
                  found < outcap; i++) {
    size_t rlen = 0;
    unsigned char* resp = fb_query(jsrt_public_dns_servers[i], hostname, want_aaaa ? FB_T_AAAA : FB_T_A, &rlen);
    if (!resp) continue;
    found += fb_parse_answers(resp, rlen, want_aaaa, out + found, outcap - found);
    free(resp);
    if (found > 0) break;  // first server that answers wins (matches wire client behavior)
  }
  return found;
}

/* Build a malloc'd addrinfo chain from resolved address strings. Uses
 * getaddrinfo with AI_NUMERICHOST so the chain is system-allocated and fully
 * compatible with uv_freeaddrinfo()/freeaddrinfo(). Caller frees the whole
 * chain with jsrt_dns_free_addrs(). */
struct addrinfo* jsrt_dns_build_addrs(const char* hostname, int family, int count) {
  (void)count;
  char addrs[8][INET6_ADDRSTRLEN];
  int n = jsrt_dns_resolve_addrs(hostname, family, addrs, 8);
  if (n <= 0) return NULL;

  struct addrinfo* head = NULL;
  struct addrinfo** tail = &head;
  struct addrinfo hints;
  memset(&hints, 0, sizeof(hints));
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;
  hints.ai_flags = AI_NUMERICHOST;  /* numeric parse: no DNS involved */

  for (int i = 0; i < n; i++) {
    struct addrinfo* ai = NULL;
    if (getaddrinfo(addrs[i], NULL, &hints, &ai) != 0 || !ai) continue;
    *tail = ai;
    tail = &ai->ai_next;
  }
  return head;
}

void jsrt_dns_free_addrs(struct addrinfo* ai) {
  while (ai) {
    struct addrinfo* next = ai->ai_next;
    free(ai->ai_addr);
    free(ai);
    ai = next;
  }
}
