#include "dns_internal.h"

// DNS record-type wrappers backed by the full DNS wire-protocol client
// (dns_resolve.c). Each record type has a callback and a promise variant.
/* DNS RR type codes (kept here to avoid a public header dependency). */
#define DNSRT_A      1
#define DNSRT_NS     2
#define DNSRT_CNAME  5
#define DNSRT_SOA    6
#define DNSRT_PTR    12
#define DNSRT_MX     15
#define DNSRT_TXT    16
#define DNSRT_AAAA   28
#define DNSRT_SRV    33
#define DNSRT_NAPTR  35
#define DNSRT_CAA    257
#define DNSRT_ANY    255

#define DNS_RESOLVE_WRAPPER(name, qtype, promise)                                   \
  static JSValue name(JSContext* ctx, JSValueConst this_val, int argc,              \
                      JSValueConst* argv) {                                         \
    return js_dns_resolve_impl(ctx, this_val, argc, argv, qtype, promise);          \
  }

DNS_RESOLVE_WRAPPER(js_dns_resolve_a,        DNSRT_A,     false)
DNS_RESOLVE_WRAPPER(js_dns_resolve_aaaa,     DNSRT_AAAA,  false)
DNS_RESOLVE_WRAPPER(js_dns_resolve_any,      DNSRT_ANY,   false)
DNS_RESOLVE_WRAPPER(js_dns_resolve_mx,       DNSRT_MX,    false)
DNS_RESOLVE_WRAPPER(js_dns_resolve_txt,      DNSRT_TXT,   false)
DNS_RESOLVE_WRAPPER(js_dns_resolve_cname,    DNSRT_CNAME, false)
DNS_RESOLVE_WRAPPER(js_dns_resolve_ns,       DNSRT_NS,    false)
DNS_RESOLVE_WRAPPER(js_dns_resolve_soa,      DNSRT_SOA,   false)
DNS_RESOLVE_WRAPPER(js_dns_resolve_srv,      DNSRT_SRV,   false)
DNS_RESOLVE_WRAPPER(js_dns_resolve_naptr,    DNSRT_NAPTR, false)
DNS_RESOLVE_WRAPPER(js_dns_resolve_ptr,      DNSRT_PTR,   false)
DNS_RESOLVE_WRAPPER(js_dns_resolve_caa,      DNSRT_CAA,   false)
DNS_RESOLVE_WRAPPER(js_dns_resolve_a_p,      DNSRT_A,     true)
DNS_RESOLVE_WRAPPER(js_dns_resolve_aaaa_p,   DNSRT_AAAA,  true)
DNS_RESOLVE_WRAPPER(js_dns_resolve_any_p,    DNSRT_ANY,   true)
DNS_RESOLVE_WRAPPER(js_dns_resolve_mx_p,     DNSRT_MX,    true)
DNS_RESOLVE_WRAPPER(js_dns_resolve_txt_p,    DNSRT_TXT,   true)
DNS_RESOLVE_WRAPPER(js_dns_resolve_cname_p,  DNSRT_CNAME, true)
DNS_RESOLVE_WRAPPER(js_dns_resolve_ns_p,     DNSRT_NS,    true)
DNS_RESOLVE_WRAPPER(js_dns_resolve_soa_p,    DNSRT_SOA,   true)
DNS_RESOLVE_WRAPPER(js_dns_resolve_srv_p,    DNSRT_SRV,   true)
DNS_RESOLVE_WRAPPER(js_dns_resolve_naptr_p,  DNSRT_NAPTR, true)
DNS_RESOLVE_WRAPPER(js_dns_resolve_ptr_p,    DNSRT_PTR,   true)
DNS_RESOLVE_WRAPPER(js_dns_resolve_caa_p,    DNSRT_CAA,   true)

// nameserver configuration lives in dns_resolve.c
extern void js_dns_resolve_set_server(const char* spec);
extern void js_dns_resolve_get_server(char* out, size_t cap);

// getServers: returns the configured DNS servers as an array of {address,port}.
static JSValue js_dns_get_servers(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue arr = JS_NewArray(ctx);
  char spec[128] = "";
  js_dns_resolve_get_server(spec, sizeof(spec));
  if (spec[0]) {
    char addr[128];
    int port = 53;
    strncpy(addr, spec, sizeof(addr) - 1); addr[sizeof(addr) - 1] = '\0';
    char* colon = strrchr(addr, ':');
    if (colon) { port = atoi(colon + 1); *colon = '\0'; }
    JSValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "address", JS_NewString(ctx, addr));
    JS_SetPropertyStr(ctx, o, "port", JS_NewInt32(ctx, port));
    JS_SetPropertyUint32(ctx, arr, 0, o);
  }
  return arr;
}

// setServers: accepts an array of DNS servers (string "ip:port" or {address,port}).
static JSValue js_dns_set_servers(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1 || !JS_IsArray(ctx, argv[0])) {
    return JS_ThrowTypeError(ctx, "servers must be an array");
  }
  JSValue first = JS_GetPropertyUint32(ctx, argv[0], 0);
  char spec[160] = "";
  if (JS_IsString(first)) {
    const char* s = JS_ToCString(ctx, first);
    if (s) { strncpy(spec, s, sizeof(spec) - 1); JS_FreeCString(ctx, s); }
  } else if (JS_IsObject(first)) {
    JSValue a = JS_GetPropertyStr(ctx, first, "address");
    JSValue p = JS_GetPropertyStr(ctx, first, "port");
    const char* s = JS_ToCString(ctx, a);
    if (s) {
      int32_t portnum = 53;
      if (JS_IsNumber(p)) JS_ToInt32(ctx, &portnum, p);
      snprintf(spec, sizeof(spec), "%s:%d", s, (int)portnum);
      JS_FreeCString(ctx, s);
    }
    JS_FreeValue(ctx, p);
  }
  JS_FreeValue(ctx, first);
  if (spec[0]) js_dns_resolve_set_server(spec);
  return JS_UNDEFINED;
}

// getDefaultResultOrder: returns the default DNS result order
static JSValue js_dns_get_default_result_order(JSContext* ctx, JSValueConst this_val, int argc,
                                                JSValueConst* argv) {
  return JS_NewString(ctx, "ipv4first");
}

// setDefaultResultOrder: sets the default DNS result order (stub - no-op)
static JSValue js_dns_set_default_result_order(JSContext* ctx, JSValueConst this_val, int argc,
                                               JSValueConst* argv) {
  return JS_UNDEFINED;
}

// Initialize node:dns module for CommonJS
JSValue JSRT_InitNodeDns(JSContext* ctx) {
  JSValue dns_obj = JS_NewObject(ctx);

  // Core DNS functions - implemented
  JS_DefinePropertyValueStr(ctx, dns_obj, "lookup", JS_NewCFunction(ctx, js_dns_lookup, "lookup", 3), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_obj, "lookupService",
                            JS_NewCFunction(ctx, js_dns_lookupservice, "lookupService", 3), JS_PROP_C_W_E);

  // Resolve methods - real async DNS queries (see dns_resolve.c)
  JS_DefinePropertyValueStr(ctx, dns_obj, "resolve", JS_NewCFunction(ctx, js_dns_resolve_a, "resolve", 3),
                            JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_obj, "resolve4", JS_NewCFunction(ctx, js_dns_resolve_a, "resolve4", 2),
                            JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_obj, "resolve6", JS_NewCFunction(ctx, js_dns_resolve_aaaa, "resolve6", 2),
                            JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_obj, "resolveMx", JS_NewCFunction(ctx, js_dns_resolve_mx, "resolveMx", 2),
                            JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_obj, "resolveTxt", JS_NewCFunction(ctx, js_dns_resolve_txt, "resolveTxt", 2),
                            JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_obj, "resolveCname", JS_NewCFunction(ctx, js_dns_resolve_cname, "resolveCname", 2),
                            JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_obj, "resolveNs", JS_NewCFunction(ctx, js_dns_resolve_ns, "resolveNs", 2),
                            JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_obj, "resolveSoa", JS_NewCFunction(ctx, js_dns_resolve_soa, "resolveSoa", 2),
                            JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_obj, "resolveSrv", JS_NewCFunction(ctx, js_dns_resolve_srv, "resolveSrv", 2),
                            JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_obj, "resolveNaptr", JS_NewCFunction(ctx, js_dns_resolve_naptr, "resolveNaptr", 2),
                            JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_obj, "resolvePtr", JS_NewCFunction(ctx, js_dns_resolve_ptr, "resolvePtr", 2),
                            JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_obj, "resolveCaa", JS_NewCFunction(ctx, js_dns_resolve_caa, "resolveCaa", 2),
                            JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_obj, "resolveAny", JS_NewCFunction(ctx, js_dns_resolve_any, "resolveAny", 2),
                            JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_obj, "reverse", JS_NewCFunction(ctx, js_dns_resolve_ptr, "reverse", 2),
                            JS_PROP_C_W_E);

  // Server management and result ordering stubs
  JS_DefinePropertyValueStr(ctx, dns_obj, "getServers",
                            JS_NewCFunction(ctx, js_dns_get_servers, "getServers", 0), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_obj, "setServers",
                            JS_NewCFunction(ctx, js_dns_set_servers, "setServers", 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_obj, "getDefaultResultOrder",
                            JS_NewCFunction(ctx, js_dns_get_default_result_order, "getDefaultResultOrder", 0),
                            JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_obj, "setDefaultResultOrder",
                            JS_NewCFunction(ctx, js_dns_set_default_result_order, "setDefaultResultOrder", 1),
                            JS_PROP_C_W_E);

  // DNS record type constants
  JSValue RRTYPE = JS_NewObject(ctx);
  JS_DefinePropertyValueStr(ctx, RRTYPE, "A", JS_NewInt32(ctx, 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, RRTYPE, "AAAA", JS_NewInt32(ctx, 28), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, RRTYPE, "CNAME", JS_NewInt32(ctx, 5), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, RRTYPE, "MX", JS_NewInt32(ctx, 15), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, RRTYPE, "NS", JS_NewInt32(ctx, 2), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, RRTYPE, "PTR", JS_NewInt32(ctx, 12), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, RRTYPE, "SOA", JS_NewInt32(ctx, 6), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, RRTYPE, "TXT", JS_NewInt32(ctx, 16), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_obj, "RRTYPE", RRTYPE, JS_PROP_C_W_E);

  // getaddrinfo hints flags
  JSValue hints = JS_NewObject(ctx);
  JS_DefinePropertyValueStr(ctx, hints, "ADDRCONFIG", JS_NewInt32(ctx, 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, hints, "ALL", JS_NewInt32(ctx, 2), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, hints, "V4MAPPED", JS_NewInt32(ctx, 4), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, hints, "NUMERICSERV", JS_NewInt32(ctx, 0), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, hints, "NUMERICHOST", JS_NewInt32(ctx, 0), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_obj, "hints", hints, JS_PROP_C_W_E);

  // Promises API
  JSValue promises = JS_NewObject(ctx);
  JS_DefinePropertyValueStr(ctx, promises, "lookup", JS_NewCFunction(ctx, js_dns_lookup_promise, "lookup", 2),
                            JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, promises, "lookupService",
                            JS_NewCFunction(ctx, js_dns_lookupservice_promise, "lookupService", 2), JS_PROP_C_W_E);

  // Promise stubs for resolve methods
  JS_DefinePropertyValueStr(ctx, promises, "resolve", JS_NewCFunction(ctx, js_dns_resolve_a_p, "resolve", 2),
                            JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, promises, "resolve4", JS_NewCFunction(ctx, js_dns_resolve_a_p, "resolve4", 1),
                            JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, promises, "resolve6", JS_NewCFunction(ctx, js_dns_resolve_aaaa_p, "resolve6", 1),
                            JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, promises, "resolveMx",
                            JS_NewCFunction(ctx, js_dns_resolve_mx_p, "resolveMx", 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, promises, "resolveTxt",
                            JS_NewCFunction(ctx, js_dns_resolve_txt_p, "resolveTxt", 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, promises, "resolveCname",
                            JS_NewCFunction(ctx, js_dns_resolve_cname_p, "resolveCname", 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, promises, "resolveNs",
                            JS_NewCFunction(ctx, js_dns_resolve_ns_p, "resolveNs", 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, promises, "resolveSoa",
                            JS_NewCFunction(ctx, js_dns_resolve_soa_p, "resolveSoa", 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, promises, "resolveSrv",
                            JS_NewCFunction(ctx, js_dns_resolve_srv_p, "resolveSrv", 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, promises, "resolveNaptr",
                            JS_NewCFunction(ctx, js_dns_resolve_naptr_p, "resolveNaptr", 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, promises, "resolvePtr",
                            JS_NewCFunction(ctx, js_dns_resolve_ptr_p, "resolvePtr", 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, promises, "resolveCaa",
                            JS_NewCFunction(ctx, js_dns_resolve_caa_p, "resolveCaa", 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, promises, "resolveAny",
                            JS_NewCFunction(ctx, js_dns_resolve_any_p, "resolveAny", 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, promises, "reverse", JS_NewCFunction(ctx, js_dns_resolve_ptr_p, "reverse", 1),
                            JS_PROP_C_W_E);

  JS_DefinePropertyValueStr(ctx, dns_obj, "promises", promises, JS_PROP_C_W_E);

  return dns_obj;
}

// Initialize node:dns module for ES modules
int js_node_dns_init(JSContext* ctx, JSModuleDef* m) {
  JSValue dns_module = JSRT_InitNodeDns(ctx);

  // Export as default
  JS_SetModuleExport(ctx, m, "default", JS_DupValue(ctx, dns_module));

  // Export individual functions with proper memory management
  JSValue lookup = JS_GetPropertyStr(ctx, dns_module, "lookup");
  JS_SetModuleExport(ctx, m, "lookup", JS_DupValue(ctx, lookup));
  JS_FreeValue(ctx, lookup);

  JSValue lookupService = JS_GetPropertyStr(ctx, dns_module, "lookupService");
  JS_SetModuleExport(ctx, m, "lookupService", JS_DupValue(ctx, lookupService));
  JS_FreeValue(ctx, lookupService);

  JSValue resolve = JS_GetPropertyStr(ctx, dns_module, "resolve");
  JS_SetModuleExport(ctx, m, "resolve", JS_DupValue(ctx, resolve));
  JS_FreeValue(ctx, resolve);

  JSValue resolve4 = JS_GetPropertyStr(ctx, dns_module, "resolve4");
  JS_SetModuleExport(ctx, m, "resolve4", JS_DupValue(ctx, resolve4));
  JS_FreeValue(ctx, resolve4);

  JSValue resolve6 = JS_GetPropertyStr(ctx, dns_module, "resolve6");
  JS_SetModuleExport(ctx, m, "resolve6", JS_DupValue(ctx, resolve6));
  JS_FreeValue(ctx, resolve6);

  JSValue reverse = JS_GetPropertyStr(ctx, dns_module, "reverse");
  JS_SetModuleExport(ctx, m, "reverse", JS_DupValue(ctx, reverse));
  JS_FreeValue(ctx, reverse);

  JSValue RRTYPE = JS_GetPropertyStr(ctx, dns_module, "RRTYPE");
  JS_SetModuleExport(ctx, m, "RRTYPE", JS_DupValue(ctx, RRTYPE));
  JS_FreeValue(ctx, RRTYPE);

  JSValue promises = JS_GetPropertyStr(ctx, dns_module, "promises");
  JS_SetModuleExport(ctx, m, "promises", JS_DupValue(ctx, promises));
  JS_FreeValue(ctx, promises);

  // Additional resolve methods
  JSValue resolveMx = JS_GetPropertyStr(ctx, dns_module, "resolveMx");
  JS_SetModuleExport(ctx, m, "resolveMx", JS_DupValue(ctx, resolveMx));
  JS_FreeValue(ctx, resolveMx);

  JSValue resolveTxt = JS_GetPropertyStr(ctx, dns_module, "resolveTxt");
  JS_SetModuleExport(ctx, m, "resolveTxt", JS_DupValue(ctx, resolveTxt));
  JS_FreeValue(ctx, resolveTxt);

  JSValue resolveCname = JS_GetPropertyStr(ctx, dns_module, "resolveCname");
  JS_SetModuleExport(ctx, m, "resolveCname", JS_DupValue(ctx, resolveCname));
  JS_FreeValue(ctx, resolveCname);

  JSValue resolveNs = JS_GetPropertyStr(ctx, dns_module, "resolveNs");
  JS_SetModuleExport(ctx, m, "resolveNs", JS_DupValue(ctx, resolveNs));
  JS_FreeValue(ctx, resolveNs);

  JSValue resolveSoa = JS_GetPropertyStr(ctx, dns_module, "resolveSoa");
  JS_SetModuleExport(ctx, m, "resolveSoa", JS_DupValue(ctx, resolveSoa));
  JS_FreeValue(ctx, resolveSoa);

  JSValue resolveSrv = JS_GetPropertyStr(ctx, dns_module, "resolveSrv");
  JS_SetModuleExport(ctx, m, "resolveSrv", JS_DupValue(ctx, resolveSrv));
  JS_FreeValue(ctx, resolveSrv);

  JSValue resolveNaptr = JS_GetPropertyStr(ctx, dns_module, "resolveNaptr");
  JS_SetModuleExport(ctx, m, "resolveNaptr", JS_DupValue(ctx, resolveNaptr));
  JS_FreeValue(ctx, resolveNaptr);

  JSValue resolvePtr = JS_GetPropertyStr(ctx, dns_module, "resolvePtr");
  JS_SetModuleExport(ctx, m, "resolvePtr", JS_DupValue(ctx, resolvePtr));
  JS_FreeValue(ctx, resolvePtr);

  JSValue resolveCaa = JS_GetPropertyStr(ctx, dns_module, "resolveCaa");
  JS_SetModuleExport(ctx, m, "resolveCaa", JS_DupValue(ctx, resolveCaa));
  JS_FreeValue(ctx, resolveCaa);

  JSValue resolveAny = JS_GetPropertyStr(ctx, dns_module, "resolveAny");
  JS_SetModuleExport(ctx, m, "resolveAny", JS_DupValue(ctx, resolveAny));
  JS_FreeValue(ctx, resolveAny);

  // Server management and result ordering
  JSValue getServers = JS_GetPropertyStr(ctx, dns_module, "getServers");
  JS_SetModuleExport(ctx, m, "getServers", JS_DupValue(ctx, getServers));
  JS_FreeValue(ctx, getServers);

  JSValue setServers = JS_GetPropertyStr(ctx, dns_module, "setServers");
  JS_SetModuleExport(ctx, m, "setServers", JS_DupValue(ctx, setServers));
  JS_FreeValue(ctx, setServers);

  JSValue getDefaultResultOrder = JS_GetPropertyStr(ctx, dns_module, "getDefaultResultOrder");
  JS_SetModuleExport(ctx, m, "getDefaultResultOrder", JS_DupValue(ctx, getDefaultResultOrder));
  JS_FreeValue(ctx, getDefaultResultOrder);

  JSValue setDefaultResultOrder = JS_GetPropertyStr(ctx, dns_module, "setDefaultResultOrder");
  JS_SetModuleExport(ctx, m, "setDefaultResultOrder", JS_DupValue(ctx, setDefaultResultOrder));
  JS_FreeValue(ctx, setDefaultResultOrder);

  // hints constants object
  JSValue hints = JS_GetPropertyStr(ctx, dns_module, "hints");
  JS_SetModuleExport(ctx, m, "hints", JS_DupValue(ctx, hints));
  JS_FreeValue(ctx, hints);

  JS_FreeValue(ctx, dns_module);

  return 0;
}

// dns/promises module initialization
JSValue JSRT_InitNodeDnsPromises(JSContext* ctx) {
  JSValue dns_promises = JS_NewObject(ctx);

  // Core DNS functions with promises - implemented
  JS_DefinePropertyValueStr(ctx, dns_promises, "lookup", JS_NewCFunction(ctx, js_dns_lookup_promise, "lookup", 2),
                            JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_promises, "lookupService",
                            JS_NewCFunction(ctx, js_dns_lookupservice_promise, "lookupService", 2), JS_PROP_C_W_E);

  // Promise stubs for resolve methods
  JS_DefinePropertyValueStr(ctx, dns_promises, "resolve",
                            JS_NewCFunction(ctx, js_dns_resolve_a_p, "resolve", 2), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_promises, "resolve4",
                            JS_NewCFunction(ctx, js_dns_resolve_a_p, "resolve4", 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_promises, "resolve6",
                            JS_NewCFunction(ctx, js_dns_resolve_aaaa_p, "resolve6", 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_promises, "resolveMx",
                            JS_NewCFunction(ctx, js_dns_resolve_mx_p, "resolveMx", 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_promises, "resolveTxt",
                            JS_NewCFunction(ctx, js_dns_resolve_txt_p, "resolveTxt", 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_promises, "resolveCname",
                            JS_NewCFunction(ctx, js_dns_resolve_cname_p, "resolveCname", 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_promises, "resolveNs",
                            JS_NewCFunction(ctx, js_dns_resolve_ns_p, "resolveNs", 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_promises, "resolveSoa",
                            JS_NewCFunction(ctx, js_dns_resolve_soa_p, "resolveSoa", 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_promises, "resolveSrv",
                            JS_NewCFunction(ctx, js_dns_resolve_srv_p, "resolveSrv", 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_promises, "resolveNaptr",
                            JS_NewCFunction(ctx, js_dns_resolve_naptr_p, "resolveNaptr", 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_promises, "resolvePtr",
                            JS_NewCFunction(ctx, js_dns_resolve_ptr_p, "resolvePtr", 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_promises, "resolveCaa",
                            JS_NewCFunction(ctx, js_dns_resolve_caa_p, "resolveCaa", 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_promises, "resolveAny",
                            JS_NewCFunction(ctx, js_dns_resolve_any_p, "resolveAny", 1), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, dns_promises, "reverse",
                            JS_NewCFunction(ctx, js_dns_resolve_ptr_p, "reverse", 1), JS_PROP_C_W_E);

  return dns_promises;
}

// dns/promises ES module initialization
int js_node_dns_promises_init(JSContext* ctx, JSModuleDef* m) {
  JSValue dns_promises = JSRT_InitNodeDnsPromises(ctx);

  // Export individual functions
  JSValue lookup = JS_GetPropertyStr(ctx, dns_promises, "lookup");
  JS_SetModuleExport(ctx, m, "lookup", JS_DupValue(ctx, lookup));
  JS_FreeValue(ctx, lookup);

  JSValue lookupService = JS_GetPropertyStr(ctx, dns_promises, "lookupService");
  JS_SetModuleExport(ctx, m, "lookupService", JS_DupValue(ctx, lookupService));
  JS_FreeValue(ctx, lookupService);

  // Resolve methods
  JSValue resolve = JS_GetPropertyStr(ctx, dns_promises, "resolve");
  JS_SetModuleExport(ctx, m, "resolve", JS_DupValue(ctx, resolve));
  JS_FreeValue(ctx, resolve);

  JSValue resolve4 = JS_GetPropertyStr(ctx, dns_promises, "resolve4");
  JS_SetModuleExport(ctx, m, "resolve4", JS_DupValue(ctx, resolve4));
  JS_FreeValue(ctx, resolve4);

  JSValue resolve6 = JS_GetPropertyStr(ctx, dns_promises, "resolve6");
  JS_SetModuleExport(ctx, m, "resolve6", JS_DupValue(ctx, resolve6));
  JS_FreeValue(ctx, resolve6);

  JSValue resolveMx = JS_GetPropertyStr(ctx, dns_promises, "resolveMx");
  JS_SetModuleExport(ctx, m, "resolveMx", JS_DupValue(ctx, resolveMx));
  JS_FreeValue(ctx, resolveMx);

  JSValue resolveTxt = JS_GetPropertyStr(ctx, dns_promises, "resolveTxt");
  JS_SetModuleExport(ctx, m, "resolveTxt", JS_DupValue(ctx, resolveTxt));
  JS_FreeValue(ctx, resolveTxt);

  JSValue resolveCname = JS_GetPropertyStr(ctx, dns_promises, "resolveCname");
  JS_SetModuleExport(ctx, m, "resolveCname", JS_DupValue(ctx, resolveCname));
  JS_FreeValue(ctx, resolveCname);

  JSValue resolveNs = JS_GetPropertyStr(ctx, dns_promises, "resolveNs");
  JS_SetModuleExport(ctx, m, "resolveNs", JS_DupValue(ctx, resolveNs));
  JS_FreeValue(ctx, resolveNs);

  JSValue resolveSoa = JS_GetPropertyStr(ctx, dns_promises, "resolveSoa");
  JS_SetModuleExport(ctx, m, "resolveSoa", JS_DupValue(ctx, resolveSoa));
  JS_FreeValue(ctx, resolveSoa);

  JSValue resolveSrv = JS_GetPropertyStr(ctx, dns_promises, "resolveSrv");
  JS_SetModuleExport(ctx, m, "resolveSrv", JS_DupValue(ctx, resolveSrv));
  JS_FreeValue(ctx, resolveSrv);

  JSValue resolveNaptr = JS_GetPropertyStr(ctx, dns_promises, "resolveNaptr");
  JS_SetModuleExport(ctx, m, "resolveNaptr", JS_DupValue(ctx, resolveNaptr));
  JS_FreeValue(ctx, resolveNaptr);

  JSValue resolvePtr = JS_GetPropertyStr(ctx, dns_promises, "resolvePtr");
  JS_SetModuleExport(ctx, m, "resolvePtr", JS_DupValue(ctx, resolvePtr));
  JS_FreeValue(ctx, resolvePtr);

  JSValue resolveCaa = JS_GetPropertyStr(ctx, dns_promises, "resolveCaa");
  JS_SetModuleExport(ctx, m, "resolveCaa", JS_DupValue(ctx, resolveCaa));
  JS_FreeValue(ctx, resolveCaa);

  JSValue resolveAny = JS_GetPropertyStr(ctx, dns_promises, "resolveAny");
  JS_SetModuleExport(ctx, m, "resolveAny", JS_DupValue(ctx, resolveAny));
  JS_FreeValue(ctx, resolveAny);

  JSValue reverse = JS_GetPropertyStr(ctx, dns_promises, "reverse");
  JS_SetModuleExport(ctx, m, "reverse", JS_DupValue(ctx, reverse));
  JS_FreeValue(ctx, reverse);

  JS_SetModuleExport(ctx, m, "default", dns_promises);

  return 0;
}
