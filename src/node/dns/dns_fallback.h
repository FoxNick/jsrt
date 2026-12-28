#ifndef JSRT_NODE_DNS_FALLBACK_H
#define JSRT_NODE_DNS_FALLBACK_H

/* getaddrinfo-free DNS fallback for platforms where bionic getaddrinfo is
 * unavailable to static binaries (Android). Public resolvers: Alibaba and
 * Tencent first (CN-optimal), Google last. */

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <netdb.h>
#endif
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

static const char* const jsrt_public_dns_servers[] = {
    "223.5.5.5",      /* AliDNS primary */
    "223.6.6.6",      /* AliDNS secondary */
    "119.29.29.29",   /* DNSPod (Tencent) primary */
    "119.28.28.28",   /* DNSPod (Tencent) secondary */
    "8.8.8.8",        /* Google fallback */
};

/* Resolve `hostname` via the DNS wire protocol against the public resolvers.
 * family: AF_INET or AF_INET6. Fills `out` with dotted address strings.
 * Returns the number of addresses found (0 = failure). Thread-safe: socket
 * ops only, runs on the libuv thread pool. */
int jsrt_dns_resolve_addrs(const char* hostname, int family, char out[][INET6_ADDRSTRLEN], int outcap);

/* Convenience: resolve and build a malloc'd addrinfo chain usable in place of
 * getaddrinfo results (ai_family/ai_addr/ai_addrlen/ai_socktype set).
 * Caller frees with jsrt_dns_free_addrs(). */
struct addrinfo* jsrt_dns_build_addrs(const char* hostname, int family, int count);

void jsrt_dns_free_addrs(struct addrinfo* ai);

#ifdef __cplusplus
}
#endif

#endif /* JSRT_NODE_DNS_FALLBACK_H */
