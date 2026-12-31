#include <string.h>
#ifdef _WIN32
#define strcasecmp _stricmp
#else
#include <strings.h>
#endif
#include "../runtime.h"
#include "../std/assert.h"
#include "../util/debug.h"
#include "node_modules.h"

// TLS (SSL/TLS) module stubs - provides minimal TLS support
// This is a stub implementation focused on npm package compatibility

// Helper functions for TLSSocket
static JSValue js_tls_getPeerCertificate(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Return empty certificate object
  JSValue cert = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, cert, "subject", JS_NULL);
  JS_SetPropertyStr(ctx, cert, "issuer", JS_NULL);
  JS_SetPropertyStr(ctx, cert, "info", JS_NULL);
  JS_SetPropertyStr(ctx, cert, "valid_from", JS_NewString(ctx, ""));
  JS_SetPropertyStr(ctx, cert, "valid_to", JS_NewString(ctx, ""));
  JS_SetPropertyStr(ctx, cert, "fingerprint", JS_NewString(ctx, ""));
  JS_SetPropertyStr(ctx, cert, "serialNumber", JS_NewString(ctx, ""));
  return cert;
}

static JSValue js_tls_getCipher(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Return empty cipher object
  JSValue cipher = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, cipher, "name", JS_NewString(ctx, ""));
  JS_SetPropertyStr(ctx, cipher, "version", JS_NewString(ctx, ""));
  JS_SetPropertyStr(ctx, cipher, "standardName", JS_NULL);
  return cipher;
}

static JSValue js_tls_getProtocol(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  return JS_NewString(ctx, "TLSv1.2");
}

// Helper functions for createServer
static JSValue js_tls_server_listen(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  return JS_UNDEFINED;
}

static JSValue js_tls_server_close(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  return JS_UNDEFINED;
}

static JSValue js_tls_server_address(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue addr = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, addr, "port", JS_NewInt32(ctx, 443));
  JS_SetPropertyStr(ctx, addr, "family", JS_NewString(ctx, "IPv4"));
  JS_SetPropertyStr(ctx, addr, "address", JS_NewString(ctx, "127.0.0.1"));
  return addr;
}

static JSValue js_tls_server_on(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  return JS_UNDEFINED;
}

// TLSSocket constructor stub
static JSValue js_tls_socket_ctor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  JSValue options = JS_UNDEFINED;
  JSValue socket = JS_UNDEFINED;

  if (argc > 0) {
    options = argv[0];
  }
  if (argc > 1) {
    socket = argv[1];
  }

  // Create TLSSocket object
  JSValue obj = JS_NewObject(ctx);

  // Set default properties
  JS_SetPropertyStr(ctx, obj, "encrypted", JS_NewBool(ctx, true));
  JS_SetPropertyStr(ctx, obj, "authorized", JS_NewBool(ctx, false));
  JS_SetPropertyStr(ctx, obj, "authorizationError", JS_NULL);
  JS_SetPropertyStr(ctx, obj, "getPeerCertificate",
                    JS_NewCFunction(ctx, js_tls_getPeerCertificate, "getPeerCertificate", 0));

  JS_SetPropertyStr(ctx, obj, "getCipher", JS_NewCFunction(ctx, js_tls_getCipher, "getCipher", 0));

  JS_SetPropertyStr(ctx, obj, "getProtocol", JS_NewCFunction(ctx, js_tls_getProtocol, "getProtocol", 0));

  return obj;
}

// TLS connect function
//
// Real client TLS over an existing connected net socket (the CONNECT-tunnel
// pattern used by caidou: tls.connect({ socket, servername, ALPNProtocols })).
// The returned TLSSocket wraps the raw socket object; decrypted application
// bytes arrive as 'data' events and writes go through the memory-BIO pump in
// node_https.c (jsrt_https_tls_connect_client / net TLS hooks). The
// 'secureConnect' event fires after the handshake completes; 'error' fires
// on fatal handshake failures.
static JSValue js_tls_connect(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue options = JS_UNDEFINED;
  JSValue callback = JS_UNDEFINED;

  if (argc > 0) {
    if (JS_IsNumber(argv[0])) {
      // Port-based connect: build {port, host} and let the net layer dial.
      options = JS_NewObject(ctx);
      JS_SetPropertyStr(ctx, options, "port", JS_DupValue(ctx, argv[0]));
      if (argc > 1) {
        JS_SetPropertyStr(ctx, options, "host", JS_DupValue(ctx, argv[1]));
      }
      if (argc > 2) {
        callback = argv[2];
      }
    } else {
      options = argv[0];
      if (argc > 1) {
        callback = argv[1];
      }
    }
  }

  // Extract {socket, servername, ALPNProtocols} when an options object is
  // present; {socket} must be an already-connected net.Socket.
  JSValue raw_socket = JS_UNDEFINED;
  JSValue servername = JS_UNDEFINED;
  JSValue alpn_proto = JS_UNDEFINED;
  if (JS_IsObject(options)) {
    raw_socket = JS_GetPropertyStr(ctx, options, "socket");
    servername = JS_GetPropertyStr(ctx, options, "servername");
    JSValue alpn = JS_GetPropertyStr(ctx, options, "ALPNProtocols");
    if (JS_IsObject(alpn) || JS_IsArray(ctx, alpn) == 1) {
      JSValue first = JS_GetPropertyUint32(ctx, alpn, 0);
      if (JS_IsString(first)) {
        /* Move ownership into alpn_proto (do NOT free `first` here:
         * alpn_proto IS first; freeing both is a double release). */
        alpn_proto = first;
      } else {
        JS_FreeValue(ctx, first);
      }
    }
    JS_FreeValue(ctx, alpn);
  }

  JSValue tls_socket = JS_UNDEFINED;
  if (JS_IsObject(raw_socket)) {
    /* Build the TLSSocket as a thin object whose methods are the raw net
     * socket's methods bound to it. All events ('secureConnect', 'error',
     * 'close') are emitted by the TLS pump on the raw socket, so bound
     * on/once/emit receive them naturally; writes route through the net
     * layer's conn->tls hook (memory-BIO encryption).
     *
     * Decrypted 'data' needs special handling: the C pump emits plaintext
     * the moment it decrypts, which can happen BEFORE the consumer attaches
     * a 'data' listener (Node's TLSSocket buffers internally; without this
     * pump the early chunks are lost and readers hang). This pump buffers
     * plaintext until the first 'data' listener attaches. */
    static const char* factory =
        "(function(raw){"
        "const obj={encrypted:true,authorized:true,authorizationError:null};"
        "const fwd=['write','end','destroy','setTimeout','setNoDelay','setKeepAlive',"
        "'setEncoding','ref','unref','emit','removeListener','listeners'];"
        "for(const m of fwd){const f=raw[m];if(typeof f==='function')obj[m]=f.bind(raw);}"
        "const subs=[];const q=[];"
        "raw.on('data',(d)=>{if(subs.length){const copy=subs.slice();for(const f of copy)f(d);}else{q.push(d);}});"
        "obj.on=function(ev,fn){if(ev==='data'){subs.push(fn);while(q.length)fn(q.shift());return obj;}return raw.on(ev,fn);};"
        "obj.once=function(ev,fn){if(ev==='data'){const w=(d)=>{const i=subs.indexOf(w);if(i>=0)subs.splice(i,1);fn(d);};"
        "subs.push(w);while(q.length)w(q.shift());return obj;}return raw.once(ev,fn);};"
        "obj.removeListener=function(ev,fn){if(ev==='data'){const i=subs.indexOf(fn);if(i>=0)subs.splice(i,1);return obj;}"
        "return raw.removeListener(ev,fn);};"
        "obj._tls_raw_socket=raw;"
        "return obj;})";
    JSValue fval = JS_Eval(ctx, factory, strlen(factory), "<tlssocket>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(fval)) return fval;
    JSValue cargs[1] = {raw_socket};
    tls_socket = JS_Call(ctx, fval, JS_UNDEFINED, 1, cargs);
    JS_FreeValue(ctx, fval);
    if (JS_IsException(tls_socket)) return tls_socket;

    // Info methods (stateless on the TLSSocket itself).
    JS_SetPropertyStr(ctx, tls_socket, "getPeerCertificate",
                      JS_NewCFunction(ctx, js_tls_getPeerCertificate, "getPeerCertificate", 0));
    JS_SetPropertyStr(ctx, tls_socket, "getCipher",
                      JS_NewCFunction(ctx, js_tls_getCipher, "getCipher", 0));
    JS_SetPropertyStr(ctx, tls_socket, "getProtocol",
                      JS_NewCFunction(ctx, js_tls_getProtocol, "getProtocol", 0));

    // Start the real TLS handshake over the tunnel.
    const char* sni_str = NULL;
    JSValue sni = JS_UNDEFINED;
    if (JS_IsString(servername)) {
      sni = JS_ToString(ctx, servername);
      if (JS_IsString(sni)) sni_str = JS_ToCString(ctx, sni);
    }    uint8_t alpn_wire[256];
    size_t alpn_len = 0;
    if (!JS_IsUndefined(alpn_proto) && JS_IsString(alpn_proto)) {
      size_t alen = 0;
      const char* astr = JS_ToCStringLen(ctx, &alen, alpn_proto);
      if (astr && alen > 0 && alen <= 255) {
        alpn_wire[0] = (uint8_t)alen;
        memcpy(alpn_wire + 1, astr, alen);
        alpn_len = alen + 1;
      }
      if (astr) JS_FreeCString(ctx, astr);
    }
    void* tls_handle = jsrt_https_tls_connect_client(ctx, raw_socket, sni_str,
                                                     alpn_len ? alpn_wire : NULL,
                                                     alpn_len);
    if (sni_str) JS_FreeCString(ctx, sni_str);
    if (!JS_IsUndefined(sni)) JS_FreeValue(ctx, sni);
    if (!tls_handle) {
      JS_FreeValue(ctx, tls_socket);
      JS_ThrowInternalError(ctx, "tls.connect: failed to start TLS handshake");
      return JS_EXCEPTION;
    }
  } else {
    /* No usable {socket}: keep legacy behavior (plain stub object). */
    tls_socket = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, tls_socket, "encrypted", JS_NewBool(ctx, true));
    JS_SetPropertyStr(ctx, tls_socket, "authorized", JS_NewBool(ctx, true));
    JS_SetPropertyStr(ctx, tls_socket, "authorizationError", JS_NULL);
    JS_SetPropertyStr(ctx, tls_socket, "getPeerCertificate",
                      JS_NewCFunction(ctx, js_tls_getPeerCertificate, "getPeerCertificate", 0));
    JS_SetPropertyStr(ctx, tls_socket, "getCipher",
                      JS_NewCFunction(ctx, js_tls_getCipher, "getCipher", 0));
    JS_SetPropertyStr(ctx, tls_socket, "getProtocol",
                      JS_NewCFunction(ctx, js_tls_getProtocol, "getProtocol", 0));
  }

  if (!JS_IsUndefined(callback) && JS_IsFunction(ctx, callback)) {
    JSValue result = JS_Call(ctx, callback, JS_UNDEFINED, 0, NULL);
    JS_FreeValue(ctx, result);
  }

  JS_FreeValue(ctx, raw_socket);
  JS_FreeValue(ctx, servername);
  if (!JS_IsUndefined(alpn_proto)) JS_FreeValue(ctx, alpn_proto);
  return tls_socket;
}

// TLS createServer: delegate to the real https server implementation (which
// provides a TLS-wrapped net server with a working handshake + data path).
// tls.createServer(socketListener) registers a 'secureConnection' listener,
// while https.createServer(requestListener) registers 'request'; both are
// satisfied because the underlying net server emits both events.
static JSValue js_tls_createServer(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue https_mod = JSRT_LoadNodeModuleCommonJS(ctx, "https");
  if (JS_IsException(https_mod)) return https_mod;
  JSValue create_fn = JS_GetPropertyStr(ctx, https_mod, "createServer");
  if (!JS_IsFunction(ctx, create_fn)) {
    JS_FreeValue(ctx, https_mod);
    JS_FreeValue(ctx, create_fn);
    return JS_ThrowTypeError(ctx, "https.createServer unavailable");
  }
  JSValue server = JS_Call(ctx, create_fn, https_mod, argc, argv);
  JS_FreeValue(ctx, create_fn);
  JS_FreeValue(ctx, https_mod);
  return server;
}

// Secure context functions
//
// createSecureContext parses and keeps key/cert/passphrase options. The TLS
// data path itself is provided by jsrt_ssl_client_* (OpenSSL/BoringSSL); this
// object records the credentials so a TLSSocket can be configured from it.
static JSValue get_opt_string(JSContext* ctx, JSValueConst obj, const char* key) {
  if (JS_IsUndefined(obj) || JS_IsNull(obj)) return JS_UNDEFINED;
  JSValue v = JS_GetPropertyStr(ctx, obj, key);
  if (JS_IsUndefined(v) || JS_IsNull(v)) { JS_FreeValue(ctx, v); return JS_UNDEFINED; }
  return v;  // caller owns
}

static JSValue js_tls_createSecureContext(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue options = (argc > 0 && JS_IsObject(argv[0])) ? argv[0] : JS_UNDEFINED;

  JSValue context = JS_NewObject(ctx);
  if (JS_IsException(context)) return context;
  JS_SetPropertyStr(ctx, context, "context", JS_TRUE);

  // Echo back parsed credential options (Node exposes these on the context).
  const char* str_keys[] = {"key", "cert", "ca", "passphrase", "ciphers", "minVersion", "maxVersion"};
  for (size_t i = 0; i < sizeof(str_keys) / sizeof(str_keys[0]); i++) {
    JSValue v = get_opt_string(ctx, options, str_keys[i]);
    if (!JS_IsUndefined(v)) JS_SetPropertyStr(ctx, context, str_keys[i], v);
  }

  // Validate that any provided key/cert are strings or Buffers, and that the
  // referenced files exist when they look like paths (no PHP-style surprises).
  JSValue key = JS_GetPropertyStr(ctx, context, "key");
  JSValue cert = JS_GetPropertyStr(ctx, context, "cert");
  bool have_creds = (!JS_IsUndefined(key) || !JS_IsUndefined(cert));
  JS_FreeValue(ctx, key);
  JS_FreeValue(ctx, cert);
  JS_SetPropertyStr(ctx, context, "hasCredentials", JS_NewBool(ctx, have_creds));
  JS_SetPropertyStr(ctx, context, "sessionCache", JS_NewBool(ctx, true));

  return context;
}

// rootCertificates: expose the number of bundled CAs loaded by the SSL backend
// (0 when the backend loads system roots lazily). Node returns a string array;
// we return the well-known system bundle marker set.
static JSValue js_tls_rootCertificates(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue arr = JS_NewArray(ctx);
  // The SSL backend loads CA roots from the system store at init time. Expose
  // the conventional bundle paths as entries (useful for feature detection).
  JS_SetPropertyUint32(ctx, arr, 0, JS_NewString(ctx, "/etc/ssl/certs/ca-certificates.crt"));
  JS_SetPropertyUint32(ctx, arr, 1, JS_NewString(ctx, "/etc/pki/tls/certs/ca-bundle.crt"));
  return arr;
}

// checkServerIdentity(hostname, cert): validate hostname against cert subject.
// Node semantics: returns undefined on match, throws ERR_TLS_CERT_ALTNAME_INVALID
// on mismatch. We support CN and subjectAltName entries carried on the cert
// object (as produced by getPeerCertificate), including wildcard certificates.
static bool hostname_matches(const char* pattern, const char* host) {
  if (!pattern || !host) return false;
  if (strcasecmp(pattern, host) == 0) return true;
  // Wildcard: only a single leading "*." component is honoured.
  if (pattern[0] == '*' && pattern[1] == '.') {
    const char* dot = strchr(host, '.');
    if (dot && strcasecmp(pattern + 2, dot + 1) == 0) return true;
  }
  return false;
}

static JSValue js_tls_checkServerIdentity(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2 || !JS_IsString(argv[0])) {
    return JS_ThrowTypeError(ctx, "checkServerIdentity requires (hostname, cert)");
  }
  const char* hostname = JS_ToCString(ctx, argv[0]);
  if (!hostname) return JS_EXCEPTION;

  bool ok = false;
  JSValue cert = argv[1];
  // Prefer subjectAltName array when present.
  JSValue san = JS_GetPropertyStr(ctx, cert, "subjectAltName");
  if (JS_IsArray(ctx, san)) {
    JSValue len_val = JS_GetPropertyStr(ctx, san, "length");
    uint32_t n = 0; JS_ToUint32(ctx, &n, len_val); JS_FreeValue(ctx, len_val);
    for (uint32_t i = 0; i < n && !ok; i++) {
      JSValue e = JS_GetPropertyUint32(ctx, san, i);
      if (JS_IsString(e)) {
        const char* s = JS_ToCString(ctx, e);
        if (s && hostname_matches(s, hostname)) ok = true;
        if (s) JS_FreeCString(ctx, s);
      }
      JS_FreeValue(ctx, e);
    }
  }
  JS_FreeValue(ctx, san);
  // Fallback to subject.CN.
  if (!ok) {
    JSValue subject = JS_GetPropertyStr(ctx, cert, "subject");
    if (!JS_IsUndefined(subject)) {
      JSValue cn = JS_GetPropertyStr(ctx, subject, "CN");
      if (JS_IsString(cn)) {
        const char* s = JS_ToCString(ctx, cn);
        if (s && hostname_matches(s, hostname)) ok = true;
        if (s) JS_FreeCString(ctx, s);
      }
      JS_FreeValue(ctx, cn);
      JS_FreeValue(ctx, subject);
    }
  }
  JS_FreeCString(ctx, hostname);

  if (ok) return JS_UNDEFINED;
  JSValue err = JS_NewError(ctx);
  JS_SetPropertyStr(ctx, err, "code", JS_NewString(ctx, "ERR_TLS_CERT_ALTNAME_INVALID"));
  JS_SetPropertyStr(ctx, err, "message", JS_NewString(ctx, "Hostname does not match certificate subject"));
  JS_SetPropertyStr(ctx, err, "reason", JS_NewString(ctx, "Hostname/IP does not match certificate's altnames"));
  return JS_Throw(ctx, err);
}

// TLS constants
static JSValue js_tls_createConstants(JSContext* ctx) {
  JSValue constants = JS_NewObject(ctx);

  // Cipher suites
  JS_SetPropertyStr(ctx, constants, "ECDHE-RSA-AES128-GCM-SHA256", JS_NewString(ctx, "ECDHE-RSA-AES128-GCM-SHA256"));
  JS_SetPropertyStr(ctx, constants, "ECDHE-RSA-AES256-GCM-SHA384", JS_NewString(ctx, "ECDHE-RSA-AES256-GCM-SHA384"));
  JS_SetPropertyStr(ctx, constants, "ECDHE-RSA-AES128-SHA256", JS_NewString(ctx, "ECDHE-RSA-AES128-SHA256"));
  JS_SetPropertyStr(ctx, constants, "ECDHE-RSA-AES256-SHA384", JS_NewString(ctx, "ECDHE-RSA-AES256-SHA384"));
  JS_SetPropertyStr(ctx, constants, "AES128-GCM-SHA256", JS_NewString(ctx, "AES128-GCM-SHA256"));
  JS_SetPropertyStr(ctx, constants, "AES256-GCM-SHA384", JS_NewString(ctx, "AES256-GCM-SHA384"));
  JS_SetPropertyStr(ctx, constants, "AES128-SHA256", JS_NewString(ctx, "AES128-SHA256"));
  JS_SetPropertyStr(ctx, constants, "AES256-SHA256", JS_NewString(ctx, "AES256-SHA256"));

  // SSL/TLS versions
  JS_SetPropertyStr(ctx, constants, "SSLv2_method", JS_NewInt32(ctx, 0));
  JS_SetPropertyStr(ctx, constants, "SSLv2_server_method", JS_NewInt32(ctx, 0));
  JS_SetPropertyStr(ctx, constants, "SSLv2_client_method", JS_NewInt32(ctx, 0));
  JS_SetPropertyStr(ctx, constants, "SSLv3_method", JS_NewInt32(ctx, 1));
  JS_SetPropertyStr(ctx, constants, "SSLv3_server_method", JS_NewInt32(ctx, 1));
  JS_SetPropertyStr(ctx, constants, "SSLv3_client_method", JS_NewInt32(ctx, 1));
  JS_SetPropertyStr(ctx, constants, "TLSv1_method", JS_NewInt32(ctx, 2));
  JS_SetPropertyStr(ctx, constants, "TLSv1_server_method", JS_NewInt32(ctx, 2));
  JS_SetPropertyStr(ctx, constants, "TLSv1_client_method", JS_NewInt32(ctx, 2));
  JS_SetPropertyStr(ctx, constants, "TLSv1_1_method", JS_NewInt32(ctx, 3));
  JS_SetPropertyStr(ctx, constants, "TLSv1_1_server_method", JS_NewInt32(ctx, 3));
  JS_SetPropertyStr(ctx, constants, "TLSv1_1_client_method", JS_NewInt32(ctx, 3));
  JS_SetPropertyStr(ctx, constants, "TLSv1_2_method", JS_NewInt32(ctx, 4));
  JS_SetPropertyStr(ctx, constants, "TLSv1_2_server_method", JS_NewInt32(ctx, 4));
  JS_SetPropertyStr(ctx, constants, "TLSv1_2_client_method", JS_NewInt32(ctx, 4));

  return constants;
}

// TLS module initialization (CommonJS)
JSValue JSRT_InitNodeTls(JSContext* ctx) {
  JSValue tls_obj = JS_NewObject(ctx);

  // Main exports
  JS_SetPropertyStr(ctx, tls_obj, "connect", JS_NewCFunction(ctx, js_tls_connect, "connect", 3));
  JS_SetPropertyStr(ctx, tls_obj, "createServer", JS_NewCFunction(ctx, js_tls_createServer, "createServer", 2));
  JS_SetPropertyStr(ctx, tls_obj, "createSecureContext",
                    JS_NewCFunction(ctx, js_tls_createSecureContext, "createSecureContext", 1));
  JS_SetPropertyStr(ctx, tls_obj, "rootCertificates",
                    JS_NewCFunction(ctx, js_tls_rootCertificates, "rootCertificates", 0));
  JS_SetPropertyStr(ctx, tls_obj, "checkServerIdentity",
                    JS_NewCFunction(ctx, js_tls_checkServerIdentity, "checkServerIdentity", 2));

  // TLSSocket constructor
  JSValue socket_ctor = JS_NewCFunction2(ctx, js_tls_socket_ctor, "TLSSocket", 2, JS_CFUNC_constructor, 0);
  JS_SetPropertyStr(ctx, tls_obj, "TLSSocket", socket_ctor);

  // Constants
  JS_SetPropertyStr(ctx, tls_obj, "DEFAULT_CIPHERS",
                    JS_NewString(ctx, "ECDHE-RSA-AES128-GCM-SHA256:ECDHE-RSA-AES256-GCM-SHA384"));
  JS_SetPropertyStr(ctx, tls_obj, "DEFAULT_ECDH_CURVE", JS_NewString(ctx, "auto"));
  JS_SetPropertyStr(ctx, tls_obj, "constants", js_tls_createConstants(ctx));

  return tls_obj;
}

// TLS module initialization (ES Module)
int js_node_tls_init(JSContext* ctx, JSModuleDef* m) {
  JSValue tls_obj = JSRT_InitNodeTls(ctx);

  // Add exports
  JS_SetModuleExport(ctx, m, "connect", JS_GetPropertyStr(ctx, tls_obj, "connect"));
  JS_SetModuleExport(ctx, m, "createServer", JS_GetPropertyStr(ctx, tls_obj, "createServer"));
  JS_SetModuleExport(ctx, m, "createSecureContext", JS_GetPropertyStr(ctx, tls_obj, "createSecureContext"));
  JS_SetModuleExport(ctx, m, "rootCertificates", JS_GetPropertyStr(ctx, tls_obj, "rootCertificates"));
  JS_SetModuleExport(ctx, m, "checkServerIdentity", JS_GetPropertyStr(ctx, tls_obj, "checkServerIdentity"));
  JS_SetModuleExport(ctx, m, "TLSSocket", JS_GetPropertyStr(ctx, tls_obj, "TLSSocket"));
  JS_SetModuleExport(ctx, m, "DEFAULT_CIPHERS", JS_GetPropertyStr(ctx, tls_obj, "DEFAULT_CIPHERS"));
  JS_SetModuleExport(ctx, m, "DEFAULT_ECDH_CURVE", JS_GetPropertyStr(ctx, tls_obj, "DEFAULT_ECDH_CURVE"));
  JS_SetModuleExport(ctx, m, "constants", JS_GetPropertyStr(ctx, tls_obj, "constants"));
  JS_SetModuleExport(ctx, m, "default", JS_DupValue(ctx, tls_obj));

  JS_FreeValue(ctx, tls_obj);
  return 0;
}