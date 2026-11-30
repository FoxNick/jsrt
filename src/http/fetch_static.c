// Static OpenSSL build - HTTP fetch implementation using static OpenSSL
//
// Previously this file redirected JSRT_RuntimeSetupHttpFetch to
// JSRT_RuntimeSetupStdFetch (src/std/fetch.c), but that implementation
// does NOT support HTTPS (no SSL/TLS handshake). This caused all
// https:// requests to send plain HTTP over port 443, resulting in
// 400 errors and "unexpected token: '<'" from HTML error pages.
//
// Now we directly include fetch.c which has full SSL/TLS support via
// jsrt_ssl_client_t and works correctly with static OpenSSL.
#include "fetch.c"
