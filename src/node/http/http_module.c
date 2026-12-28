#include <ctype.h>
#include <stdint.h>
#include "../../util/debug.h"
#include "../../util/jsutils.h"
#include "../net/net_internal.h"
#include "http_client.h"
#include "http_internal.h"

// Global variables
__thread JSClassID js_http_server_class_id;
__thread JSClassID js_http_request_class_id;
__thread JSClassID js_http_response_class_id;
__thread JSClassID js_http_client_request_class_id;
__thread JSClassID js_http_agent_class_id;

// Helper function to add EventEmitter methods and proper inheritance
void setup_event_emitter_inheritance(JSContext* ctx, JSValue obj) {
  JSValue events_module = JSRT_LoadNodeModuleCommonJS(ctx, "events");
  if (!JS_IsException(events_module)) {
    JSValue event_emitter = JS_GetPropertyStr(ctx, events_module, "EventEmitter");
    if (!JS_IsException(event_emitter)) {
      JSValue prototype = JS_GetPropertyStr(ctx, event_emitter, "prototype");
      if (!JS_IsException(prototype)) {
        // Set up proper prototype chain
        JS_SetPrototype(ctx, obj, prototype);

        // Copy ALL EventEmitter methods (must match EventEmitter.prototype in node_events.c)
        const char* methods[] = {
          "on", "addListener", "emit", "once", "removeListener", "off",
          "removeAllListeners", "listenerCount", "prependListener",
          "prependOnceListener", "eventNames", "listeners", "rawListeners",
          "setMaxListeners", "getMaxListeners", NULL
        };
        for (int i = 0; methods[i]; i++) {
          JSValue method = JS_GetPropertyStr(ctx, prototype, methods[i]);
          if (JS_IsFunction(ctx, method)) {
            JS_SetPropertyStr(ctx, obj, methods[i], JS_DupValue(ctx, method));
          }
          JS_FreeValue(ctx, method);
        }

        // Initialize EventEmitter state
        JS_SetPropertyStr(ctx, obj, "_events", JS_NewObject(ctx));
        JS_SetPropertyStr(ctx, obj, "_eventsCount", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, obj, "_maxListeners", JS_NewInt32(ctx, 10));
      }
      JS_FreeValue(ctx, prototype);
    }
    JS_FreeValue(ctx, event_emitter);
    JS_FreeValue(ctx, events_module);
  }
}

// Configure TLS on the underlying net.Server of an HTTP server. Used by
// https.createServer to turn the plain net server into a TLS server. ssl_ctx
// is an OpenSSL SSL_CTX* (owned by the https module). Returns 0 on success.
int jsrt_http_server_set_ssl(JSContext* ctx, JSValue server, void* ssl_ctx) {
  JSHttpServer* hs = JS_GetOpaque(server, js_http_server_class_id);
  if (!hs) return -1;
  JSNetServer* ns = JS_GetOpaque(hs->net_server, js_server_class_id);
  if (!ns) return -1;
  ns->ssl_ctx = ssl_ctx;
  return 0;
}

// Main HTTP createServer function
JSValue js_http_create_server(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue server = js_http_server_constructor(ctx, JS_UNDEFINED, 0, NULL);

  JSValueConst request_listener = (argc > 0 && JS_IsFunction(ctx, argv[0]))
                                      ? argv[0]
                                      : ((argc > 1 && JS_IsFunction(ctx, argv[1])) ? argv[1] : JS_UNDEFINED);

  if (!JS_IsUndefined(request_listener)) {
    // Add request listener
    JSValue on_method = JS_GetPropertyStr(ctx, server, "on");
    if (JS_IsFunction(ctx, on_method)) {
      JSValue args[] = {JS_NewString(ctx, "request"), JS_DupValue(ctx, request_listener)};
      JS_Call(ctx, on_method, server, 2, args);
      JS_FreeValue(ctx, args[0]);
      JS_FreeValue(ctx, args[1]);
    }
    JS_FreeValue(ctx, on_method);
  }

  // Set up connection handler for the underlying net server
  JSHttpServer* http_server = JS_GetOpaque(server, js_http_server_class_id);
  if (http_server) {
    JSValue net_on_method = JS_GetPropertyStr(ctx, http_server->net_server, "on");
    if (JS_IsFunction(ctx, net_on_method)) {
      JSValue handler_data = JS_DupValue(ctx, server);
      JSValue connection_handler = JS_NewCFunctionData(ctx, js_http_net_connection_handler, 1, 0, 1, &handler_data);
      JS_FreeValue(ctx, handler_data);

      JSValue args[] = {JS_NewString(ctx, "connection"), connection_handler};
      JSValue result = JS_Call(ctx, net_on_method, http_server->net_server, 2, args);
      JS_FreeValue(ctx, result);
      JS_FreeValue(ctx, args[0]);
      // DO NOT free connection_handler (args[1]) - it needs to persist for event callbacks
      // The event system will manage its lifecycle
    }
    JS_FreeValue(ctx, net_on_method);
  }
  return server;
}

// Helper to parse URL string into components
static int parse_url_components(JSContext* ctx, const char* url_str, char** host, int* port, char** path,
                                char** protocol) {
  // Basic URL parsing: http://host:port/path
  // For simplicity, only support http:// for now
  const char* p = url_str;

  // Check protocol
  if (strncmp(p, "http://", 7) == 0) {
    *protocol = strdup("http:");
    p += 7;
    *port = 80;
  } else if (strncmp(p, "https://", 8) == 0) {
    *protocol = strdup("https:");
    p += 8;
    *port = 443;
  } else {
    // Assume http if no protocol
    *protocol = strdup("http:");
    *port = 80;
  }

  // Extract host and optional port. Authority may be an IPv6 literal in
  // brackets ([::1]:8080); only a ':' after ']' is a port separator.
  const char* path_start = strchr(p, '/');
  const char* authority_end = path_start ? path_start : p + strlen(p);
  const char* port_search_start = p;
  if (port_search_start < authority_end && *port_search_start == '[') {
    const char* bracket_end = memchr(port_search_start + 1, ']', (size_t)(authority_end - port_search_start - 1));
    if (bracket_end) {
      port_search_start = bracket_end + 1;
    }
  }
  const char* port_start = NULL;
  if (port_search_start < authority_end) {
    port_start = memchr(port_search_start, ':', (size_t)(authority_end - port_search_start));
  }

  // Determine host length
  size_t host_len;
  if (port_start && port_start < authority_end) {
    // Port specified
    host_len = port_start - p;
    port_start++;  // Skip ':'
    *port = atoi(port_start);
  } else {
    host_len = (size_t)(authority_end - p);
  }

  *host = malloc(host_len + 1);
  if (!*host) {
    free(*protocol);
    return -1;
  }
  memcpy(*host, p, host_len);
  (*host)[host_len] = '\0';

  // Extract path
  if (path_start) {
    *path = strdup(path_start);
  } else {
    *path = strdup("/");
  }

  return 0;
}

// Socket data handler for client response parsing
static JSValue http_client_socket_data_handler(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv,
                                               int magic, JSValueConst* func_data) {
  if (argc < 1 || !func_data) {
    return JS_UNDEFINED;
  }

  int64_t raw_ptr = 0;
  if (JS_ToInt64Ext(ctx, &raw_ptr, func_data[0])) {
    return JS_UNDEFINED;
  }

  JSHTTPClientRequest* client_req = (JSHTTPClientRequest*)(uintptr_t)raw_ptr;
  if (!client_req) {
    return JS_UNDEFINED;
  }

  JSRT_Debug_Truncated("[debug] client handler req=%p argc=%d\n", client_req, argc);

  // Parse received data with llhttp. Unified extraction accepts ArrayBuffer /
  // SharedArrayBuffer / TypedArray / DataView / string with correct byteOffset
  // and no residual TypeError on class mismatch.
  jsrt_bytes_t data_bytes;
  if (jsrt_to_bytes(ctx, &data_bytes, argv[0]) == 0 && data_bytes.start != NULL) {
    llhttp_errno_t perr =
        llhttp_execute(&client_req->parser, (const char*)data_bytes.start, data_bytes.length);
    jsrt_bytes_free(ctx, &data_bytes);
    if (perr != HPE_OK && getenv("JSRT_DEBUG")) {
      JSRT_Debug_Truncated("[debug] llhttp_execute err=%d reason=%s\n", perr,
                           llhttp_get_error_reason(&client_req->parser));
    }
  }

  return JS_UNDEFINED;
}

// Socket error handler: forward net-layer errors (ECONNREFUSED, DNS failure,
// timeouts) to the ClientRequest 'error' event and clean up the request.
static JSValue http_client_socket_error_handler(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) return JS_UNDEFINED;
  JSValue client_req_val = JS_GetPropertyStr(ctx, this_val, "_clientRequest");
  if (!JS_IsUndefined(client_req_val)) {
    JSHTTPClientRequest* client_req = JS_GetOpaque(client_req_val, js_http_client_request_class_id);
    if (client_req) {
      client_req->finished = true;
    }
    JSValue emit = JS_GetPropertyStr(ctx, client_req_val, "emit");
    if (JS_IsFunction(ctx, emit)) {
      JSValue args[] = {JS_NewString(ctx, "error"), JS_DupValue(ctx, argv[0])};
      JS_Call(ctx, emit, client_req_val, 2, args);
      JS_FreeValue(ctx, args[0]);
      JS_FreeValue(ctx, args[1]);
    }
    JS_FreeValue(ctx, emit);
  }
  JS_FreeValue(ctx, client_req_val);
  return JS_UNDEFINED;
}

// Socket connect handler for client requests
static JSValue http_client_socket_connect_handler(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {  JSValue client_req_val = JS_GetPropertyStr(ctx, this_val, "_clientRequest");
  if (!JS_IsUndefined(client_req_val)) {
    // CRITICAL FIX: Send pending headers FIRST, before emitting 'socket' event
    // The socket is already connected at this point (ready event just fired)
    // If end() was called before socket connected, headers are pending
    JSHTTPClientRequest* client_req = JS_GetOpaque(client_req_val, js_http_client_request_class_id);
    if (client_req && client_req->finished && !client_req->headers_sent) {
      // Headers were not sent because socket wasn't connected
      // Send them now before user code sees the socket
      send_headers(client_req);
    }

    // Now emit 'socket' event on ClientRequest
    JSValue emit = JS_GetPropertyStr(ctx, client_req_val, "emit");
    if (JS_IsFunction(ctx, emit)) {
      JSValue args[] = {JS_NewString(ctx, "socket"), JS_DupValue(ctx, this_val)};
      JSValue result = JS_Call(ctx, emit, client_req_val, 2, args);
      JS_FreeValue(ctx, result);
      JS_FreeValue(ctx, args[0]);
      JS_FreeValue(ctx, args[1]);
    }
    JS_FreeValue(ctx, emit);
  }
  JS_FreeValue(ctx, client_req_val);
  return JS_UNDEFINED;
}

// HTTP request function (full implementation)
JSValue js_http_request(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "http.request requires URL or options");
  }

  // Create ClientRequest object
  JSValue client_req = js_http_client_request_constructor(ctx, JS_UNDEFINED, 0, NULL);
  if (JS_IsException(client_req)) {
    return client_req;
  }

  JSHTTPClientRequest* req_data = JS_GetOpaque(client_req, js_http_client_request_class_id);
  if (!req_data) {
    JS_FreeValue(ctx, client_req);
    return JS_ThrowTypeError(ctx, "Failed to create ClientRequest");
  }
  JSRT_Debug_Truncated("[debug] new ClientRequest %p\n", req_data);

  // Parse URL or options
  JSValue options = JS_UNDEFINED;
  if (JS_IsString(argv[0])) {
    // URL string provided
    const char* url_str = JS_ToCString(ctx, argv[0]);
    if (url_str) {
      // Store URL property on ClientRequest object
      JS_SetPropertyStr(ctx, client_req, "url", JS_NewString(ctx, url_str));

      char* host = NULL;
      char* path = NULL;
      char* protocol = NULL;
      int port = 80;

      if (parse_url_components(ctx, url_str, &host, &port, &path, &protocol) == 0) {
        // Update client request with parsed values
        free(req_data->host);
        free(req_data->path);
        free(req_data->protocol);
        req_data->host = host;
        req_data->port = port;
        req_data->path = path;
        req_data->protocol = protocol;
      }
      JS_FreeCString(ctx, url_str);
    }

    // Check for options in second argument
    if (argc > 1 && JS_IsObject(argv[1])) {
      options = JS_DupValue(ctx, argv[1]);
    }
  } else if (JS_IsObject(argv[0])) {
    // Options object provided
    options = JS_DupValue(ctx, argv[0]);

    // Extract host
    JSValue host_val = JS_GetPropertyStr(ctx, options, "host");
    if (JS_IsString(host_val)) {
      const char* host = JS_ToCString(ctx, host_val);
      if (host) {
        free(req_data->host);
        req_data->host = strdup(host);
        JS_FreeCString(ctx, host);
      }
    }
    JS_FreeValue(ctx, host_val);

    // Extract port
    JSValue port_val = JS_GetPropertyStr(ctx, options, "port");
    if (JS_IsNumber(port_val)) {
      int32_t port;
      JS_ToInt32(ctx, &port, port_val);
      req_data->port = port;
    }
    JS_FreeValue(ctx, port_val);

    // Extract path
    JSValue path_val = JS_GetPropertyStr(ctx, options, "path");
    if (JS_IsString(path_val)) {
      const char* path = JS_ToCString(ctx, path_val);
      if (path) {
        free(req_data->path);
        req_data->path = strdup(path);
        JS_FreeCString(ctx, path);
      }
    }
    JS_FreeValue(ctx, path_val);

    // Extract method
    JSValue method_val = JS_GetPropertyStr(ctx, options, "method");
    if (JS_IsString(method_val)) {
      const char* method = JS_ToCString(ctx, method_val);
      if (method) {
        free(req_data->method);
        req_data->method = strdup(method);
        JS_FreeCString(ctx, method);
      }
    }
    JS_FreeValue(ctx, method_val);

    // Extract headers
    JSValue headers_val = JS_GetPropertyStr(ctx, options, "headers");
    if (JS_IsObject(headers_val)) {
      JSPropertyEnum* tab;
      uint32_t len;
      if (JS_GetOwnPropertyNames(ctx, &tab, &len, headers_val, JS_GPN_STRING_MASK) == 0) {
        for (uint32_t i = 0; i < len; i++) {
          JSValue key = JS_AtomToString(ctx, tab[i].atom);
          JSValue value = JS_GetProperty(ctx, headers_val, tab[i].atom);

          const char* key_str = JS_ToCString(ctx, key);
          const char* value_str = JS_ToCString(ctx, value);

          if (key_str && value_str) {
            // Normalize header name to lowercase for consistent access
            size_t key_len = strlen(key_str);
            char* lower_key = malloc(key_len + 1);
            if (lower_key) {
              for (size_t j = 0; j < key_len; j++) {
                lower_key[j] = (char)tolower((unsigned char)key_str[j]);
              }
              lower_key[key_len] = '\0';
              JS_SetPropertyStr(ctx, req_data->headers, lower_key, JS_NewString(ctx, value_str));
              free(lower_key);
            }
          }

          if (key_str)
            JS_FreeCString(ctx, key_str);
          if (value_str)
            JS_FreeCString(ctx, value_str);

          JS_FreeValue(ctx, key);
          JS_FreeValue(ctx, value);
          JS_FreeAtom(ctx, tab[i].atom);
        }
        js_free(ctx, tab);
      }
    }
    JS_FreeValue(ctx, headers_val);
  }

  // Set default headers
  JSValue host_header = JS_GetPropertyStr(ctx, req_data->headers, "host");
  if (JS_IsUndefined(host_header)) {
    if (req_data->host) {
      char host_header_val[512];
      if (req_data->port == 80 || req_data->port == 443) {
        snprintf(host_header_val, sizeof(host_header_val), "%s", req_data->host);
      } else {
        snprintf(host_header_val, sizeof(host_header_val), "%s:%d", req_data->host, req_data->port);
      }
      JS_SetPropertyStr(ctx, req_data->headers, "host", JS_NewString(ctx, host_header_val));
    }
  }
  JS_FreeValue(ctx, host_header);

  // Set Connection: close by default (no keep-alive for now)
  JSValue connection_header = JS_GetPropertyStr(ctx, req_data->headers, "connection");
  if (JS_IsUndefined(connection_header)) {
    JS_SetPropertyStr(ctx, req_data->headers, "connection", JS_NewString(ctx, "close"));
  }
  JS_FreeValue(ctx, connection_header);

  // Create TCP socket and connect
  JSValue net_module = JSRT_LoadNodeModuleCommonJS(ctx, "net");
  if (JS_IsException(net_module)) {
    JS_FreeValue(ctx, client_req);
    if (!JS_IsUndefined(options))
      JS_FreeValue(ctx, options);
    return net_module;
  }

  JSValue socket_constructor = JS_GetPropertyStr(ctx, net_module, "Socket");
  JSValue socket = JS_CallConstructor(ctx, socket_constructor, 0, NULL);
  JS_FreeValue(ctx, socket_constructor);
  JS_FreeValue(ctx, net_module);

  if (JS_IsException(socket)) {
    JS_FreeValue(ctx, client_req);
    if (!JS_IsUndefined(options))
      JS_FreeValue(ctx, options);
    return socket;
  }

  // Store socket in ClientRequest
  req_data->socket = JS_DupValue(ctx, socket);
  JSNetConnection* socket_conn = JS_GetOpaque(socket, js_socket_class_id);
  if (socket_conn) {
    socket_conn->is_http_client = true;
    if (!JS_IsUndefined(socket_conn->client_request_obj)) {
      JS_FreeValue(ctx, socket_conn->client_request_obj);
    }
    socket_conn->client_request_obj = JS_DupValue(ctx, client_req);
  }

  // Create IncomingMessage for response
  req_data->response_obj = js_http_request_constructor(ctx, JS_UNDEFINED, 0, NULL);

  // Set up socket event handlers
  JSValue on_method = JS_GetPropertyStr(ctx, socket, "on");
  if (JS_IsFunction(ctx, on_method)) {
    // Store client request reference on socket for data handler
    JS_SetPropertyStr(ctx, socket, "_clientRequest", JS_DupValue(ctx, client_req));

    // on('data') - parse HTTP response
    JSValue handler_data = jsrt_ptr_to_js(ctx, req_data);
    JSValue data_handler = JS_NewCFunctionData(ctx, http_client_socket_data_handler, 1, 0, 1, &handler_data);
    JS_FreeValue(ctx, handler_data);
    JSValue args[] = {JS_NewString(ctx, "data"), data_handler};
    JSValue result = JS_Call(ctx, on_method, socket, 2, args);
    if (JS_IsException(result)) {
      JSValue exception = JS_GetException(ctx);
      const char* err = JS_ToCString(ctx, exception);
      JSRT_Debug_Truncated("[debug] failed to attach data handler: %s\n", err ? err : "<unknown>");
      JS_FreeCString(ctx, err);
      JS_FreeValue(ctx, exception);
    }
    JS_FreeValue(ctx, result);
    JS_FreeValue(ctx, args[0]);
    // data_handler is now owned by event system

    // on('ready') - emit 'socket' event on request (socket emits 'ready' not 'connect')
    JSValue connect_handler = JS_NewCFunction(ctx, http_client_socket_connect_handler, "connectHandler", 0);
    JSValue connect_args[] = {JS_NewString(ctx, "ready"), connect_handler};
    result = JS_Call(ctx, on_method, socket, 2, connect_args);
    JS_FreeValue(ctx, result);
    JS_FreeValue(ctx, connect_args[0]);

    // on('error') - forward socket errors (e.g. ECONNREFUSED from connect) to
    // the ClientRequest. Without this the net layer's error event has no
    // listener and the request hangs forever with no callback (observed with
    // axios in Nodecat: dead upstreams produce silent hangs).
    JSValue error_handler = JS_NewCFunction(ctx, http_client_socket_error_handler, "errorHandler", 1);
    JSValue error_args[] = {JS_NewString(ctx, "error"), error_handler};
    result = JS_Call(ctx, on_method, socket, 2, error_args);
    JS_FreeValue(ctx, result);
    JS_FreeValue(ctx, error_args[0]);
  }
  JS_FreeValue(ctx, on_method);

  // Connect socket
  JSValue connect_method = JS_GetPropertyStr(ctx, socket, "connect");
  if (JS_IsFunction(ctx, connect_method)) {
    JSValue connect_args[] = {JS_NewInt32(ctx, req_data->port),
                              JS_NewString(ctx, req_data->host ? req_data->host : "localhost")};
    JSValue result = JS_Call(ctx, connect_method, socket, 2, connect_args);
    JS_FreeValue(ctx, result);
    JS_FreeValue(ctx, connect_args[0]);
    JS_FreeValue(ctx, connect_args[1]);
  }
  JS_FreeValue(ctx, connect_method);
  JS_FreeValue(ctx, socket);

  // Register callback if provided (last argument)
  int callback_idx = argc - 1;
  if (callback_idx >= 0 && JS_IsFunction(ctx, argv[callback_idx])) {
    JSValue on_method = JS_GetPropertyStr(ctx, client_req, "on");
    if (JS_IsFunction(ctx, on_method)) {
      JSValue args[] = {JS_NewString(ctx, "response"), JS_DupValue(ctx, argv[callback_idx])};
      JSValue result = JS_Call(ctx, on_method, client_req, 2, args);
      JS_FreeValue(ctx, result);
      JS_FreeValue(ctx, args[0]);
      JS_FreeValue(ctx, args[1]);
    }
    JS_FreeValue(ctx, on_method);
  }

  if (!JS_IsUndefined(options)) {
    JS_FreeValue(ctx, options);
  }

  return client_req;
}

// HTTP get function (convenience wrapper)
JSValue js_http_get(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Call http.request() with method: 'GET'
  JSValue client_req = js_http_request(ctx, this_val, argc, argv);
  if (JS_IsException(client_req)) {
    return client_req;
  }

  // Automatically call end()
  JSValue end_method = JS_GetPropertyStr(ctx, client_req, "end");
  if (JS_IsFunction(ctx, end_method)) {
    JSValue result = JS_Call(ctx, end_method, client_req, 0, NULL);
    JS_FreeValue(ctx, result);
  }
  JS_FreeValue(ctx, end_method);

  return client_req;
}

// HTTP Agent constructor for connection pooling
JSValue js_http_agent_constructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  JSValue agent;

  // For ES6 class inheritance: use new_target's prototype
  if (JS_IsObject(new_target)) {
    JSValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
    if (JS_IsObject(proto)) {
      agent = JS_NewObjectProto(ctx, proto);
    } else {
      agent = JS_NewObject(ctx);
    }
    JS_FreeValue(ctx, proto);
  } else {
    agent = JS_NewObject(ctx);
  }

  // Set default properties
  JS_SetPropertyStr(ctx, agent, "maxSockets", JS_NewInt32(ctx, 5));
  JS_SetPropertyStr(ctx, agent, "maxFreeSockets", JS_NewInt32(ctx, 256));
  JS_SetPropertyStr(ctx, agent, "timeout", JS_NewInt32(ctx, 30000));  // 30 seconds
  JS_SetPropertyStr(ctx, agent, "keepAlive", JS_TRUE);
  JS_SetPropertyStr(ctx, agent, "protocol", JS_NewString(ctx, "http:"));

  // Parse options if provided
  if (argc > 0 && JS_IsObject(argv[0])) {
    JSValue maxSockets = JS_GetPropertyStr(ctx, argv[0], "maxSockets");
    if (JS_IsNumber(maxSockets)) {
      JS_SetPropertyStr(ctx, agent, "maxSockets", JS_DupValue(ctx, maxSockets));
    }
    JS_FreeValue(ctx, maxSockets);

    JSValue keepAlive = JS_GetPropertyStr(ctx, argv[0], "keepAlive");
    if (JS_IsBool(keepAlive)) {
      JS_SetPropertyStr(ctx, agent, "keepAlive", JS_DupValue(ctx, keepAlive));
    }
    JS_FreeValue(ctx, keepAlive);
  }

  return agent;
}

// Class definitions
static JSClassDef js_http_server_class = {
    "Server",
    .finalizer = js_http_server_finalizer,
};

static JSClassDef js_http_response_class = {
    "ServerResponse",
    .finalizer = js_http_response_finalizer,
};

static JSClassDef js_http_request_class = {
    "IncomingMessage",
    .finalizer = js_http_request_finalizer,
};

static JSClassDef js_http_client_request_class = {
    "ClientRequest",
    .finalizer = js_http_client_request_finalizer,
};

// Module initialization
JSValue JSRT_InitNodeHttp(JSContext* ctx) {
  JSValue http_module = JS_NewObject(ctx);

  // Register class IDs
  JS_NewClassID(&js_http_server_class_id);
  JS_NewClassID(&js_http_response_class_id);
  JS_NewClassID(&js_http_request_class_id);
  JS_NewClassID(&js_http_client_request_class_id);

  // Create class definitions
  JS_NewClass(JS_GetRuntime(ctx), js_http_server_class_id, &js_http_server_class);
  JS_NewClass(JS_GetRuntime(ctx), js_http_response_class_id, &js_http_response_class);
  JS_NewClass(JS_GetRuntime(ctx), js_http_request_class_id, &js_http_request_class);
  JS_NewClass(JS_GetRuntime(ctx), js_http_client_request_class_id, &js_http_client_request_class);

  // Create constructors
  JSValue server_ctor = JS_NewCFunction2(ctx, js_http_server_constructor, "Server", 0, JS_CFUNC_constructor, 0);
  JSValue response_ctor =
      JS_NewCFunction2(ctx, js_http_response_constructor, "ServerResponse", 0, JS_CFUNC_constructor, 0);
  // Node.js registers these as legacy callable constructors: `IncomingMessage.call(obj)`
  // is legal and used by mock/legacy-inheritance patterns. JS_CFUNC_constructor would
  // throw "must be called with new", so use constructor_or_func for requests.
  JSValue request_ctor =
      JS_NewCFunction2(ctx, js_http_request_constructor, "IncomingMessage", 0, JS_CFUNC_constructor_or_func, 0);

  // Create constructors for client
  JSValue client_request_ctor =
      JS_NewCFunction2(ctx, js_http_client_request_constructor, "ClientRequest", 0, JS_CFUNC_constructor, 0);

  // Module functions
  JS_SetPropertyStr(ctx, http_module, "createServer", JS_NewCFunction(ctx, js_http_create_server, "createServer", 1));
  JS_SetPropertyStr(ctx, http_module, "request", JS_NewCFunction(ctx, js_http_request, "request", 3));
  JS_SetPropertyStr(ctx, http_module, "get", JS_NewCFunction(ctx, js_http_get, "get", 3));

  // HTTP Agent class with connection pooling
  JSValue agent_ctor = JS_NewCFunction2(ctx, js_http_agent_constructor, "Agent", 1, JS_CFUNC_constructor, 0);
  JSValue agent_proto = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, agent_ctor, "prototype", agent_proto);
  JS_SetPropertyStr(ctx, http_module, "Agent", agent_ctor);

  // Create prototypes for constructors (required for Object.create() and inheritance)
  JSValue server_proto = JS_NewObject(ctx);
  JSValue response_proto = JS_NewObject(ctx);
  JSValue request_proto = JS_NewObject(ctx);
  JSValue client_request_proto = JS_NewObject(ctx);

  // Set prototype properties for constructors
  JS_SetPropertyStr(ctx, server_ctor, "prototype", server_proto);
  JS_SetPropertyStr(ctx, response_ctor, "prototype", response_proto);
  JS_SetPropertyStr(ctx, request_ctor, "prototype", request_proto);
  JS_SetPropertyStr(ctx, client_request_ctor, "prototype", client_request_proto);

  // Set constructor back-reference on prototypes
  JS_SetPropertyStr(ctx, server_proto, "constructor", JS_DupValue(ctx, server_ctor));
  JS_SetPropertyStr(ctx, response_proto, "constructor", JS_DupValue(ctx, response_ctor));
  JS_SetPropertyStr(ctx, request_proto, "constructor", JS_DupValue(ctx, request_ctor));
  JS_SetPropertyStr(ctx, client_request_proto, "constructor", JS_DupValue(ctx, client_request_ctor));

  // Wrap ServerResponse in a JS function so `ServerResponse.call(obj)` works like
  // Node's legacy callable constructor (ES5 inheritance / light-my-request mocks).
  // A bare JS_CFUNC_constructor throws "must be called with new" when .call()'d.
  {
    JSValue init_fn = JS_NewCFunction(ctx, js_http_response_init_generic, "__jsrt_initServerResponse", 0);
    const char* wrapper_src =
        "(function(nativeCtor, init) {\n"
        "  'use strict';\n"
        "  function ServerResponse(req) {\n"
        "    if (new.target) {\n"
        "      return Reflect.construct(nativeCtor, [req], new.target);\n"
        "    }\n"
        "    if (this !== undefined && this !== globalThis) {\n"
        "      init.call(this, req);\n"
        "      return this;\n"
        "    }\n"
        "    return Reflect.construct(nativeCtor, [req]);\n"
        "  }\n"
        "  ServerResponse.prototype = nativeCtor.prototype;\n"
        "  Object.defineProperty(ServerResponse.prototype, 'constructor', {\n"
        "    value: ServerResponse, writable: true, configurable: true\n"
        "  });\n"
        "  Object.setPrototypeOf(ServerResponse, nativeCtor);\n"
        "  ServerResponse.__native = nativeCtor;\n"
        "  return ServerResponse;\n"
        "})";
    JSValue factory = JS_Eval(ctx, wrapper_src, strlen(wrapper_src),
                              "<jsrt:server-response-wrapper>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(factory)) {
      JS_FreeValue(ctx, init_fn);
      JS_FreeValue(ctx, factory);
    } else {
      JSValue args[2] = {JS_DupValue(ctx, response_ctor), JS_DupValue(ctx, init_fn)};
      JSValue wrapper = JS_Call(ctx, factory, JS_UNDEFINED, 2, args);
      JS_FreeValue(ctx, args[0]);
      JS_FreeValue(ctx, args[1]);
      JS_FreeValue(ctx, factory);
      if (!JS_IsException(wrapper)) {
        JS_FreeValue(ctx, response_ctor);
        response_ctor = wrapper;
      } else {
        JS_FreeValue(ctx, wrapper);
      }
    }
    JS_FreeValue(ctx, init_fn);
  }

  // Export constructors
  JS_SetPropertyStr(ctx, http_module, "Server", server_ctor);
  JS_SetPropertyStr(ctx, http_module, "ServerResponse", response_ctor);
  JS_SetPropertyStr(ctx, http_module, "IncomingMessage", request_ctor);
  JS_SetPropertyStr(ctx, http_module, "ClientRequest", client_request_ctor);

  // HTTP methods constants
  JS_SetPropertyStr(ctx, http_module, "METHODS", JS_NewArray(ctx));
  JSValue methods = JS_GetPropertyStr(ctx, http_module, "METHODS");
  const char* http_methods[] = {"GET", "POST", "PUT", "DELETE", "HEAD", "OPTIONS", "PATCH", NULL};
  for (int i = 0; http_methods[i]; i++) {
    JS_SetPropertyUint32(ctx, methods, i, JS_NewString(ctx, http_methods[i]));
  }
  JS_FreeValue(ctx, methods);

  // Status codes
  JSValue status_codes = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, status_codes, "200", JS_NewString(ctx, "OK"));
  JS_SetPropertyStr(ctx, status_codes, "404", JS_NewString(ctx, "Not Found"));
  JS_SetPropertyStr(ctx, status_codes, "500", JS_NewString(ctx, "Internal Server Error"));
  JS_SetPropertyStr(ctx, http_module, "STATUS_CODES", status_codes);

  // Global agent with connection pooling
  JSValue globalAgent = js_http_agent_constructor(ctx, JS_UNDEFINED, 0, NULL);
  JS_SetPropertyStr(ctx, globalAgent, "maxSockets", JS_NewInt32(ctx, 5));
  JS_SetPropertyStr(ctx, globalAgent, "maxFreeSockets", JS_NewInt32(ctx, 256));
  JS_SetPropertyStr(ctx, globalAgent, "keepAlive", JS_TRUE);
  JS_SetPropertyStr(ctx, globalAgent, "protocol", JS_NewString(ctx, "http:"));
  JS_SetPropertyStr(ctx, http_module, "globalAgent", globalAgent);

  // ---- Node 22 compatibility: header validation + Web API aliases ----
  {
    static const char HTTP_ALIAS_JS[] =
      "(function(h){\n"
      "  if (typeof h.maxHeaderSize !== 'number') h.maxHeaderSize = 16384;\n"
      "  function invalidToken(name){ var e=new TypeError('Invalid HTTP token'); e.code='ERR_INVALID_HTTP_TOKEN'; throw e; }\n"
      "  function invalidChar(name){ var e=new TypeError('Invalid character in header content'); e.code='ERR_INVALID_CHAR'; throw e; }\n"
      "  if (typeof h.validateHeaderName !== 'function') h.validateHeaderName = function(name){\n"
      "    var s=String(name); if(!s) invalidToken(name);\n"
      "    if(!/^[!#$%&'*+\\-.^_`|~0-9A-Za-z]+$/.test(s)) invalidToken(name);\n"
      "  };\n"
      "  if (typeof h.validateHeaderValue !== 'function') h.validateHeaderValue = function(name,value){\n"
      "    var s=String(value); if(/[\\x00-\\x08\\x0A-\\x1F\\x7F]/.test(s)) invalidChar(name);\n"
      "  };\n"
      "  // OutgoingMessage base class (facade: Node streams inherit from it).\n"
      "  if (typeof h.OutgoingMessage !== 'function') h.OutgoingMessage = function OutgoingMessage(){};\n"
      "  // WebSocket / MessageEvent / CloseEvent — reuse globals when present.\n"
      "  var g = globalThis;\n"
      "  if (typeof h.WebSocket !== 'function') h.WebSocket = (typeof g.WebSocket === 'function') ? g.WebSocket : function WebSocket(url){ this.url=String(url||''); this.readyState=0; };\n"
      "  if (typeof h.MessageEvent !== 'function') h.MessageEvent = (typeof g.MessageEvent === 'function') ? g.MessageEvent : function MessageEvent(type,opts){ this.type=String(type); opts=opts||{}; this.data=opts.data; };\n"
      "  if (typeof h.CloseEvent !== 'function') h.CloseEvent = function CloseEvent(type,opts){ this.type=String(type); opts=opts||{}; this.code=opts.code||0; this.reason=opts.reason||''; };\n"
      "  return h;\n"
      "})";
    JSValue fn = JS_Eval(ctx, HTTP_ALIAS_JS, strlen(HTTP_ALIAS_JS) - 1, "<http-alias>", JS_EVAL_TYPE_GLOBAL);
    if (!JS_IsException(fn)) {
      JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, 1, &http_module);
      JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, fn);
  }

  return http_module;
}

// ES Module support
int js_node_http_init(JSContext* ctx, JSModuleDef* m) {
  JSValue http_module = JSRT_InitNodeHttp(ctx);

  // Export individual functions with proper memory management
  JSValue createServer = JS_GetPropertyStr(ctx, http_module, "createServer");
  JS_SetModuleExport(ctx, m, "createServer", JS_DupValue(ctx, createServer));
  JS_FreeValue(ctx, createServer);

  JSValue request = JS_GetPropertyStr(ctx, http_module, "request");
  JS_SetModuleExport(ctx, m, "request", JS_DupValue(ctx, request));
  JS_FreeValue(ctx, request);

  JSValue get = JS_GetPropertyStr(ctx, http_module, "get");
  JS_SetModuleExport(ctx, m, "get", JS_DupValue(ctx, get));
  JS_FreeValue(ctx, get);

  JSValue Agent = JS_GetPropertyStr(ctx, http_module, "Agent");
  JS_SetModuleExport(ctx, m, "Agent", JS_DupValue(ctx, Agent));
  JS_FreeValue(ctx, Agent);

  JSValue ClientRequest = JS_GetPropertyStr(ctx, http_module, "ClientRequest");
  JS_SetModuleExport(ctx, m, "ClientRequest", JS_DupValue(ctx, ClientRequest));
  JS_FreeValue(ctx, ClientRequest);

  JSValue globalAgent = JS_GetPropertyStr(ctx, http_module, "globalAgent");
  JS_SetModuleExport(ctx, m, "globalAgent", JS_DupValue(ctx, globalAgent));
  JS_FreeValue(ctx, globalAgent);

  JSValue Server = JS_GetPropertyStr(ctx, http_module, "Server");
  JS_SetModuleExport(ctx, m, "Server", JS_DupValue(ctx, Server));
  JS_FreeValue(ctx, Server);

  JSValue ServerResponse = JS_GetPropertyStr(ctx, http_module, "ServerResponse");
  JS_SetModuleExport(ctx, m, "ServerResponse", JS_DupValue(ctx, ServerResponse));
  JS_FreeValue(ctx, ServerResponse);

  JSValue IncomingMessage = JS_GetPropertyStr(ctx, http_module, "IncomingMessage");
  JS_SetModuleExport(ctx, m, "IncomingMessage", JS_DupValue(ctx, IncomingMessage));
  JS_FreeValue(ctx, IncomingMessage);

  JSValue METHODS = JS_GetPropertyStr(ctx, http_module, "METHODS");
  JS_SetModuleExport(ctx, m, "METHODS", JS_DupValue(ctx, METHODS));
  JS_FreeValue(ctx, METHODS);

  JSValue STATUS_CODES = JS_GetPropertyStr(ctx, http_module, "STATUS_CODES");
  JS_SetModuleExport(ctx, m, "STATUS_CODES", JS_DupValue(ctx, STATUS_CODES));
  JS_FreeValue(ctx, STATUS_CODES);

  // Also export the whole module as default
  JS_SetModuleExport(ctx, m, "default", JS_DupValue(ctx, http_module));

  JS_FreeValue(ctx, http_module);
  return 0;
}
