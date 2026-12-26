/* Process-per-runtime DNS resolution cache (see dns_cache.h). */
#include "dns_cache.h"

#include <netdb.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#include <uv.h>

#include "../runtime.h"

#include "dns_cache.h"

struct JSRT_DnsCacheEntry {
  char host[256];                   /* lowercased hostname, NUL-terminated */
  int family;                       /* AF_INET / AF_INET6 */
  struct sockaddr_storage addr;     /* port zeroed; callers stamp their own */
  uint64_t expires_ms;              /* monotonic uv_hrtime()/1e6 based */
  uint64_t insert_seq;              /* monotonic insertion counter for FIFO tie-break */
};

struct JSRT_DnsCache {
  struct JSRT_DnsCacheEntry entries[JSRT_DNS_CACHE_MAX_ENTRIES];
  size_t count;
  uint64_t next_seq;
};

JSRT_DnsCache* jsrt_dns_cache_new(void) {
  return calloc(1, sizeof(JSRT_DnsCache));
}

void jsrt_dns_cache_free(JSRT_DnsCache* cache) {
  free(cache);
}

JSRT_DnsCache* jsrt_dns_cache_for_runtime(void* runtime) {
  JSRT_Runtime* rt = (JSRT_Runtime*)runtime;
  if (!rt) {
    return NULL;
  }
  if (!rt->dns_cache) {
    rt->dns_cache = jsrt_dns_cache_new();
  }
  return (JSRT_DnsCache*)rt->dns_cache;
}

static uint64_t dns_cache_now_ms(void) {
  return uv_hrtime() / 1000000u;
}

/* Lowercase into `lower` (size 256). Returns 0 when host is empty/too long. */
static int dns_cache_lower_host(const char* host, char lower[256]) {
  size_t len = strlen(host);
  if (len == 0 || len >= 256) {
    return 0;
  }
  for (size_t i = 0; i < len; i++) {
    char c = host[i];
    if (c >= 'A' && c <= 'Z') {
      c = (char)(c - 'A' + 'a');
    }
    lower[i] = c;
  }
  lower[len] = '\0';
  return 1;
}

int jsrt_dns_cache_lookup(JSRT_DnsCache* cache, const char* host,
                          struct sockaddr_storage* out_sockaddr,
                          int* out_family) {
  if (!cache || !host || !out_sockaddr || !out_family) {
    return 0;
  }

  char lower[256];
  if (!dns_cache_lower_host(host, lower)) {
    return 0;
  }
  uint64_t now = dns_cache_now_ms();

  for (size_t i = 0; i < JSRT_DNS_CACHE_MAX_ENTRIES; i++) {
    struct JSRT_DnsCacheEntry* e = &cache->entries[i];
    if (e->host[0] == '\0' || strcmp(e->host, lower) != 0) {
      continue;
    }
    if (now >= e->expires_ms) {
      /* Expired: drop lazily and miss. */
      memset(e, 0, sizeof(*e));
      if (cache->count > 0) {
        cache->count--;
      }
      return 0;
    }
    memcpy(out_sockaddr, &e->addr, sizeof(*out_sockaddr));
    *out_family = e->family;
    return 1;
  }
  return 0;
}

void jsrt_dns_cache_store(JSRT_DnsCache* cache, const char* host,
                          const struct addrinfo* res) {
  if (!cache || !host || !res || !res->ai_addr) {
    return;
  }
  if (res->ai_family != AF_INET && res->ai_family != AF_INET6) {
    return;  /* only families we can reconnect with directly */
  }
  if (res->ai_addrlen > sizeof(struct sockaddr_storage)) {
    return;
  }

  char lower[256];
  if (!dns_cache_lower_host(host, lower)) {
    return;
  }
  uint64_t now = dns_cache_now_ms();

  /* Refresh an existing fresh entry in place. */
  for (size_t i = 0; i < JSRT_DNS_CACHE_MAX_ENTRIES; i++) {
    struct JSRT_DnsCacheEntry* e = &cache->entries[i];
    if (e->host[0] != '\0' && strcmp(e->host, lower) == 0) {
      if (now < e->expires_ms) {
        e->family = res->ai_family;
        memcpy(&e->addr, res->ai_addr, res->ai_addrlen);
        e->expires_ms = now + JSRT_DNS_CACHE_TTL_MS;
        return;
      }
      /* Expired duplicate: reclaim below. */
      memset(e, 0, sizeof(*e));
      if (cache->count > 0) {
        cache->count--;
      }
      break;
    }
  }

  /* New entry: first free slot, else evict the earliest-inserted entry
   * (FIFO by insert_seq; expires_ms alone ties for same-ms inserts). */
  struct JSRT_DnsCacheEntry* slot = NULL;
  for (size_t i = 0; i < JSRT_DNS_CACHE_MAX_ENTRIES; i++) {
    if (cache->entries[i].host[0] == '\0') {
      slot = &cache->entries[i];
      cache->count++;
      break;
    }
  }
  if (!slot) {
    slot = &cache->entries[0];
    for (size_t i = 1; i < JSRT_DNS_CACHE_MAX_ENTRIES; i++) {
      if (cache->entries[i].insert_seq < slot->insert_seq) {
        slot = &cache->entries[i];
      }
    }
  }

  size_t copy = strlen(lower);
  memcpy(slot->host, lower, copy + 1);
  slot->family = res->ai_family;
  memset(&slot->addr, 0, sizeof(slot->addr));
  memcpy(&slot->addr, res->ai_addr, res->ai_addrlen);
  /* Enforce the "port zeroed" contract: getaddrinfo results may carry the
   * resolved service port (fetch passes one), net passes NULL. Every caller
   * stamps its own destination port on lookup, so a stale port here would
   * silently connect to the wrong service if a caller forgot to stamp. */
  if (slot->family == AF_INET) {
    ((struct sockaddr_in*)&slot->addr)->sin_port = 0;
  } else {
    ((struct sockaddr_in6*)&slot->addr)->sin6_port = 0;
  }
  slot->expires_ms = now + JSRT_DNS_CACHE_TTL_MS;
  slot->insert_seq = cache->next_seq++;
}
