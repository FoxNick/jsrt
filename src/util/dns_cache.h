#ifndef __JSRT_DNS_CACHE_H__
#define __JSRT_DNS_CACHE_H__

/* Process-per-runtime DNS resolution cache.
 *
 * Both the net socket connect path and the fetch path resolve hostnames
 * with uv_getaddrinfo on every connect. This cache stores the first
 * addrinfo result for each host and reuses it within a short TTL, which
 * removes repeated resolver round-trips for high-frequency connections to
 * the same host (e.g. repeated fetches / socket reconnects to one host).
 *
 * Semantics:
 *  - Keyed by lowercased hostname (DNS is case-insensitive); stores only
 *    the first addrinfo entry, with the port field zeroed - every caller
 *    stamps its own destination port on the sockaddr before connecting.
 *  - Failed lookups are never cached (negative results would shadow a
 *    transient resolver failure for the whole TTL).
 *  - Entries expire after JSRT_DNS_CACHE_TTL_MS. Capacity is bounded; the
 *    earliest-expiring entry is reclaimed when full.
 *  - Not thread-safe: the cache belongs to one runtime and is only touched
 *    from that runtime's libuv loop thread (getaddrinfo and its callback
 *    run on the same loop).
 */

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#endif
#include <stddef.h>

typedef struct JSRT_DnsCache JSRT_DnsCache;

/* TTL for cached resolutions (milliseconds). Overridable at compile time
 * (e.g. for the module's unit test), defaults to 30s. */
#ifndef JSRT_DNS_CACHE_TTL_MS
#define JSRT_DNS_CACHE_TTL_MS 30000ULL
#endif
/* Maximum number of cached hostnames per runtime. */
#define JSRT_DNS_CACHE_MAX_ENTRIES 32

JSRT_DnsCache* jsrt_dns_cache_new(void);
void jsrt_dns_cache_free(JSRT_DnsCache* cache);

/* Fetch-or-create the cache attached to a JSRT_Runtime. The runtime stores
 * it as the opaque `dns_cache` pointer (void*) and frees it in
 * JSRT_RuntimeFree. Returns NULL on allocation failure (callers then
 * resolve uncached). Passing a runtime that is not a JSRT_Runtime is a
 * caller bug; the pointer is only stored, never dereferenced here. */
JSRT_DnsCache* jsrt_dns_cache_for_runtime(void* runtime);

/* Lookup. Returns 1 and fills `out_sockaddr` / `out_family` on a hit
 * (port left zeroed), 0 on miss or expiry. `host` must not be NULL. */
int jsrt_dns_cache_lookup(JSRT_DnsCache* cache, const char* host,
                          struct sockaddr_storage* out_sockaddr,
                          int* out_family);

/* Store the first addrinfo entry of a successful resolution. `host` and
 * `res` must not be NULL; `res->ai_addr` must be non-NULL. */
void jsrt_dns_cache_store(JSRT_DnsCache* cache, const char* host,
                          const struct addrinfo* res);

#endif
