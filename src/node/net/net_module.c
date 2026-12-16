#include <uv.h>
#include "net_internal.h"

// Class IDs for networking classes (exported, not static)
__thread JSClassID js_server_class_id;
__thread JSClassID js_socket_class_id;

// Deferred cleanup list for handles with embedded structs
// These will be freed after uv_loop_close to avoid use-after-free during uv_walk
typedef struct cleanup_item {
  void* ptr;
  struct cleanup_item* next;
} cleanup_item_t;

static cleanup_item_t* cleanup_list_head = NULL;
static uv_mutex_t cleanup_mutex;
static bool cleanup_mutex_initialized = false;

void net_add_to_cleanup_list(void* ptr) {
  if (!cleanup_mutex_initialized) {
    uv_mutex_init(&cleanup_mutex);
    cleanup_mutex_initialized = true;
  }

  cleanup_item_t* item = (cleanup_item_t*)malloc(sizeof(cleanup_item_t));
  item->ptr = ptr;

  uv_mutex_lock(&cleanup_mutex);
  item->next = cleanup_list_head;
  cleanup_list_head = item;
  uv_mutex_unlock(&cleanup_mutex);
}

void net_cleanup_deferred() {
  if (!cleanup_mutex_initialized) {
    return;
  }

  uv_mutex_lock(&cleanup_mutex);
  cleanup_item_t* current = cleanup_list_head;
  while (current) {
    cleanup_item_t* next = current->next;
    free(current->ptr);  // Free the actual socket/server struct
    free(current);       // Free the list item
    current = next;
  }
  cleanup_list_head = NULL;
  uv_mutex_unlock(&cleanup_mutex);

  uv_mutex_destroy(&cleanup_mutex);
  cleanup_mutex_initialized = false;
}

// Class definitions
static JSClassDef js_socket_class = {
    "Socket",
    .finalizer = js_socket_finalizer,
};

static JSClassDef js_server_class = {
    "Server",
    .finalizer = js_server_finalizer,
};

// Main module functions
JSValue js_net_create_server(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  return js_server_constructor(ctx, JS_UNDEFINED, argc, argv);
}

JSValue js_net_connect(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue socket = js_socket_constructor(ctx, JS_UNDEFINED, 0, NULL);
  if (JS_IsException(socket)) {
    return socket;
  }

  // Call connect on the socket
  JSValue connect_method = JS_GetPropertyStr(ctx, socket, "connect");
  JSValue result = JS_Call(ctx, connect_method, socket, argc, argv);
  JS_FreeValue(ctx, connect_method);

  if (JS_IsException(result)) {
    JS_FreeValue(ctx, socket);
    return result;
  }

  JS_FreeValue(ctx, result);

  // Support optional connect listener (matches Node.js behaviour)
  int callback_index = -1;
  for (int i = argc - 1; i >= 0; i--) {
    if (JS_IsFunction(ctx, argv[i])) {
      callback_index = i;
      break;
    }
  }

  if (callback_index != -1) {
    JSValue once_method = JS_GetPropertyStr(ctx, socket, "once");
    bool listener_attached = false;

    if (JS_IsFunction(ctx, once_method)) {
      JSValue event_name = JS_NewString(ctx, "connect");
      if (!JS_IsException(event_name)) {
        JSValue listener = JS_DupValue(ctx, argv[callback_index]);
        JSValue args[] = {event_name, listener};
        JSValue attach_result = JS_Call(ctx, once_method, socket, 2, args);
        if (!JS_IsException(attach_result)) {
          listener_attached = true;
        } else {
          JSValue exception = JS_GetException(ctx);
          JS_FreeValue(ctx, exception);
        }
        JS_FreeValue(ctx, attach_result);
        JS_FreeValue(ctx, args[1]);
        JS_FreeValue(ctx, args[0]);
      } else {
        JSValue exception = JS_GetException(ctx);
        JS_FreeValue(ctx, exception);
      }
    }
    JS_FreeValue(ctx, once_method);

    if (!listener_attached) {
      JSValue on_method = JS_GetPropertyStr(ctx, socket, "on");
      if (JS_IsFunction(ctx, on_method)) {
        JSValue event_name = JS_NewString(ctx, "connect");
        if (!JS_IsException(event_name)) {
          JSValue listener = JS_DupValue(ctx, argv[callback_index]);
          JSValue args[] = {event_name, listener};
          JSValue attach_result = JS_Call(ctx, on_method, socket, 2, args);
          if (JS_IsException(attach_result)) {
            JSValue exception = JS_GetException(ctx);
            JS_FreeValue(ctx, exception);
          }
          JS_FreeValue(ctx, attach_result);
          JS_FreeValue(ctx, args[1]);
          JS_FreeValue(ctx, args[0]);
        } else {
          JSValue exception = JS_GetException(ctx);
          JS_FreeValue(ctx, exception);
        }
      }
      JS_FreeValue(ctx, on_method);
    }
  }

  return socket;
}

// IP utility functions
JSValue js_net_is_ip(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_NewInt32(ctx, 0);
  }

  const char* input = JS_ToCString(ctx, argv[0]);
  if (!input) {
    return JS_NewInt32(ctx, 0);
  }

  // Try IPv4
  struct sockaddr_in addr4;
  if (uv_ip4_addr(input, 0, &addr4) == 0) {
    JS_FreeCString(ctx, input);
    return JS_NewInt32(ctx, 4);
  }

  // Try IPv6
  struct sockaddr_in6 addr6;
  if (uv_ip6_addr(input, 0, &addr6) == 0) {
    JS_FreeCString(ctx, input);
    return JS_NewInt32(ctx, 6);
  }

  JS_FreeCString(ctx, input);
  return JS_NewInt32(ctx, 0);
}

JSValue js_net_is_ipv4(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }

  const char* input = JS_ToCString(ctx, argv[0]);
  if (!input) {
    return JS_FALSE;
  }

  struct sockaddr_in addr;
  bool is_ipv4 = (uv_ip4_addr(input, 0, &addr) == 0);
  JS_FreeCString(ctx, input);

  return JS_NewBool(ctx, is_ipv4);
}

JSValue js_net_is_ipv6(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }

  const char* input = JS_ToCString(ctx, argv[0]);
  if (!input) {
    return JS_FALSE;
  }

  struct sockaddr_in6 addr;
  bool is_ipv6 = (uv_ip6_addr(input, 0, &addr) == 0);
  JS_FreeCString(ctx, input);

  return JS_NewBool(ctx, is_ipv6);
}

// Module initialization
JSValue JSRT_InitNodeNet(JSContext* ctx) {
  JSValue net_module = JS_NewObject(ctx);

  // Register class IDs
  JS_NewClassID(&js_socket_class_id);
  JS_NewClassID(&js_server_class_id);

  // Create class definitions
  JS_NewClass(JS_GetRuntime(ctx), js_socket_class_id, &js_socket_class);
  JS_NewClass(JS_GetRuntime(ctx), js_server_class_id, &js_server_class);

  // Create constructors
  JSValue socket_ctor = JS_NewCFunction2(ctx, js_socket_constructor, "Socket", 0, JS_CFUNC_constructor, 0);
  JSValue server_ctor = JS_NewCFunction2(ctx, js_server_constructor, "Server", 0, JS_CFUNC_constructor, 0);

  // Module functions
  JS_SetPropertyStr(ctx, net_module, "createServer", JS_NewCFunction(ctx, js_net_create_server, "createServer", 1));
  JS_SetPropertyStr(ctx, net_module, "connect", JS_NewCFunction(ctx, js_net_connect, "connect", 2));
  JS_SetPropertyStr(ctx, net_module, "createConnection", JS_NewCFunction(ctx, js_net_connect, "createConnection", 2));

  // IP utility functions
  JS_SetPropertyStr(ctx, net_module, "isIP", JS_NewCFunction(ctx, js_net_is_ip, "isIP", 1));
  JS_SetPropertyStr(ctx, net_module, "isIPv4", JS_NewCFunction(ctx, js_net_is_ipv4, "isIPv4", 1));
  JS_SetPropertyStr(ctx, net_module, "isIPv6", JS_NewCFunction(ctx, js_net_is_ipv6, "isIPv6", 1));

  // Export constructors
  JS_SetPropertyStr(ctx, net_module, "Socket", socket_ctor);
  JS_SetPropertyStr(ctx, net_module, "Server", server_ctor);

  // ---- Node 22 compatibility: BlockList / SocketAddress / autoSelectFamily ----
  {
    static const char NET_ALIAS_JS[] =
      "(function(m){\n"
      "  function BlockList() { if (!(this instanceof BlockList)) return new BlockList(); this.rules=[]; }\n"
      "  BlockList.prototype.addAddress = function (addr, family, action) {\n"
      "    this.rules.push({ type:'address', address:String(addr), family:family, action:action||'allow' });\n"
      "  };\n"
      "  BlockList.prototype.addRange = function (start, end, family, action) {\n"
      "    this.rules.push({ type:'range', start:String(start), end:String(end), action:action||'allow' });\n"
      "  };\n"
      "  BlockList.prototype.addSubnet = function (network, prefix, family, action) {\n"
      "    this.rules.push({ type:'subnet', network:String(network), prefix:prefix, action:action||'allow' });\n"
      "  };\n"
      "  BlockList.prototype.check = function (addr, family) {\n"
      "    var a=String(addr);\n"
      "    for (var i=0;i<this.rules.length;i++){ var r=this.rules[i];\n"
      "      if (r.type==='address' && r.address===a) return true;\n"
      "    }\n"
      "    return false;\n"
      "  };\n"
      "  BlockList.prototype.getRules = function () { return this.rules.slice(); };\n"
      "  if (typeof m.BlockList !== 'function') m.BlockList = BlockList;\n"
      "  function SocketAddress(opts) { if (!(this instanceof SocketAddress)) return new SocketAddress(opts);\n"
      "    opts=opts||{}; this.address=opts.address||''; this.port=opts.port||0;\n"
      "    this.family=opts.family||'ipv4'; this.flowlabel=opts.flowlabel||0; this.scopeid=opts.scopeid||0;\n"
      "  }\n"
      "  if (typeof m.SocketAddress !== 'function') m.SocketAddress = SocketAddress;\n"
      "  var _auto=true, _attempt=750;\n"
      "  if (typeof m.getDefaultAutoSelectFamily !== 'function') m.getDefaultAutoSelectFamily=function(){return _auto;};\n"
      "  if (typeof m.setDefaultAutoSelectFamily !== 'function') m.setDefaultAutoSelectFamily=function(v){_auto=!!v;};\n"
      "  if (typeof m.getDefaultAutoSelectFamilyAttemptTimeout !== 'function') m.getDefaultAutoSelectFamilyAttemptTimeout=function(){return _attempt;};\n"
      "  if (typeof m.setDefaultAutoSelectFamilyAttemptTimeout !== 'function') m.setDefaultAutoSelectFamilyAttemptTimeout=function(v){_attempt=v>>>0;};\n"
      "  return m;\n"
      "})";
    JSValue fn = JS_Eval(ctx, NET_ALIAS_JS, strlen(NET_ALIAS_JS) - 1, "<net-alias>", JS_EVAL_TYPE_GLOBAL);
    if (!JS_IsException(fn)) {
      JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, 1, &net_module);
      JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, fn);
  }

  return net_module;
}

// ES Module support
int js_node_net_init(JSContext* ctx, JSModuleDef* m) {
  JSValue net_module = JSRT_InitNodeNet(ctx);

  // Export individual functions with proper memory management
  JSValue createServer = JS_GetPropertyStr(ctx, net_module, "createServer");
  JS_SetModuleExport(ctx, m, "createServer", JS_DupValue(ctx, createServer));
  JS_FreeValue(ctx, createServer);

  JSValue connect = JS_GetPropertyStr(ctx, net_module, "connect");
  JS_SetModuleExport(ctx, m, "connect", JS_DupValue(ctx, connect));
  JS_FreeValue(ctx, connect);

  JSValue createConnection = JS_GetPropertyStr(ctx, net_module, "createConnection");
  JS_SetModuleExport(ctx, m, "createConnection", JS_DupValue(ctx, createConnection));
  JS_FreeValue(ctx, createConnection);

  JSValue Socket = JS_GetPropertyStr(ctx, net_module, "Socket");
  JS_SetModuleExport(ctx, m, "Socket", JS_DupValue(ctx, Socket));
  JS_FreeValue(ctx, Socket);

  JSValue Server = JS_GetPropertyStr(ctx, net_module, "Server");
  JS_SetModuleExport(ctx, m, "Server", JS_DupValue(ctx, Server));
  JS_FreeValue(ctx, Server);

  // IP utility functions
  JSValue isIP = JS_GetPropertyStr(ctx, net_module, "isIP");
  JS_SetModuleExport(ctx, m, "isIP", JS_DupValue(ctx, isIP));
  JS_FreeValue(ctx, isIP);

  JSValue isIPv4 = JS_GetPropertyStr(ctx, net_module, "isIPv4");
  JS_SetModuleExport(ctx, m, "isIPv4", JS_DupValue(ctx, isIPv4));
  JS_FreeValue(ctx, isIPv4);

  JSValue isIPv6 = JS_GetPropertyStr(ctx, net_module, "isIPv6");
  JS_SetModuleExport(ctx, m, "isIPv6", JS_DupValue(ctx, isIPv6));
  JS_FreeValue(ctx, isIPv6);

  // BlockList / SocketAddress / autoSelectFamily accessors (implemented in JS compat layer).
  static const char* net_extra_names[] = {
    "BlockList", "SocketAddress", "getDefaultAutoSelectFamily", "setDefaultAutoSelectFamily",
    "getDefaultAutoSelectFamilyAttemptTimeout", "setDefaultAutoSelectFamilyAttemptTimeout", NULL
  };
  for (int i = 0; net_extra_names[i]; i++) {
    JSValue v = JS_GetPropertyStr(ctx, net_module, net_extra_names[i]);
    if (!JS_IsUndefined(v)) JS_SetModuleExport(ctx, m, net_extra_names[i], v);
    else JS_FreeValue(ctx, v);
  }

  // Also export the whole module as default
  JS_SetModuleExport(ctx, m, "default", JS_DupValue(ctx, net_module));

  JS_FreeValue(ctx, net_module);
  return 0;
}
