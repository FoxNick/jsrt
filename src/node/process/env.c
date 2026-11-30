#include <stdlib.h>
#include <string.h>
#include "process.h"

#ifdef _WIN32
#include <windows.h>
#else
extern char** environ;
#endif

/*
 * Node-compatible process.env.
 *
 * The previous implementation returned a fresh snapshot object on every
 * access and had no setter, so `process.env.FOO = 'bar'` was silently ignored.
 * That broke the "configure a binary path via an env var" workflow: JS code
 * could not set PHP_PATH/PYTHON_PATH/PATH and have child processes inherit it.
 *
 * Here process.env is a single cached Proxy whose traps map directly onto the
 * process environment (getenv/setenv/unsetenv). Assignments therefore really
 * update the C environ, which libuv's uv_spawn/execvpe reads for PATH lookup
 * and which execFile/exec inherit when no explicit env option is supplied.
 */

/* The proxy is cached on the process object itself (see js_process_get_env),
 * not in a global, so each JSContext gets its own process.env. */

/* Enumerate all environment keys into a JS array of strings. */
static JSValue env_keys(JSContext* ctx) {
  JSValue arr = JS_NewArray(ctx);
  uint32_t idx = 0;
#ifdef _WIN32
  LPCH env_strings = GetEnvironmentStrings();
  if (env_strings) {
    LPCH cur = env_strings;
    while (*cur) {
      char* eq = strchr(cur, '=');
      if (eq) {
        JSValue k = JS_NewStringLen(ctx, cur, (size_t)(eq - cur));
        JS_SetPropertyUint32(ctx, arr, idx++, k);
      }
      cur += strlen(cur) + 1;
    }
    FreeEnvironmentStrings(env_strings);
  }
#else
  if (environ) {
    for (char** e = environ; *e; e++) {
      const char* eq = strchr(*e, '=');
      size_t klen = eq ? (size_t)(eq - *e) : strlen(*e);
      JSValue k = JS_NewStringLen(ctx, *e, klen);
      JS_SetPropertyUint32(ctx, arr, idx++, k);
    }
  }
#endif
  return arr;
}

/* Read a single env var; undefined when unset. */
static JSValue env_get(JSContext* ctx, const char* key) {
#ifdef _WIN32
  char buf[32768];
  DWORD n = GetEnvironmentVariableA(key, buf, sizeof(buf));
  if (n == 0) return JS_UNDEFINED;
  return JS_NewStringLen(ctx, buf, n);
#else
  const char* v = getenv(key);
  return v ? JS_NewString(ctx, v) : JS_UNDEFINED;
#endif
}

static void env_set(JSContext* ctx, const char* key, const char* val) {
  (void)ctx;
#ifdef _WIN32
  _putenv_s(key, val);
#else
  setenv(key, val, 1);
#endif
}

static void env_del(const char* key) {
#ifdef _WIN32
  _putenv_s(key, "");
#else
  unsetenv(key);
#endif
}

/*
 * We implement the Proxy traps in a small JS snippet (clearer than hand-rolling
 * CFunction traps that must manage atoms/property descriptors). It receives a
 * native object exposing get/set/del/keys helpers implemented in C below.
 */
JSValue js_process_get_env(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)this_val; (void)argc; (void)argv;

  /* Cache the proxy on the context's global object. Using the global (instead
   * of a C global or the process object) gives per-context isolation AND a
   * stable identity: process.env === process.env is true. */
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue cached = JS_GetPropertyStr(ctx, global, "__jsrtEnvProxy");
  JS_FreeValue(ctx, global);
  if (!JS_IsUndefined(cached)) {
    return cached;
  }

  /* Native helper object used by the JS Proxy traps. */
  JSValue host = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, host, "_get", JS_NewCFunction(ctx, js_process_env_get, "get", 1));
  JS_SetPropertyStr(ctx, host, "_set", JS_NewCFunction(ctx, js_process_env_set, "set", 2));
  JS_SetPropertyStr(ctx, host, "_del", JS_NewCFunction(ctx, js_process_env_del, "del", 1));
  JS_SetPropertyStr(ctx, host, "_keys", JS_NewCFunction(ctx, js_process_env_keys, "keys", 0));

  const char* code =
    "(function(host) {"
    "  var target = {};"
    "  var handler = {"
    "    get: function(t, key) {"
    "      if (typeof key === 'symbol') return undefined;"
    "      return host._get(key);"
    "    },"
    "    set: function(t, key, value) {"
    "      if (typeof key === 'symbol') return true;"
    "      host._set(key, String(value));"
    "      return true;"
    "    },"
    "    deleteProperty: function(t, key) {"
    "      host._del(key);"
    "      return true;"
    "    },"
    "    has: function(t, key) { return host._get(key) !== undefined; },"
    "    ownKeys: function(t) { return host._keys(); },"
    "    getOwnPropertyDescriptor: function(t, key) {"
    "      var v = host._get(key);"
    "      if (v === undefined) return undefined;"
    "      return { value: v, enumerable: true, configurable: true, writable: true };"
    "    }"
    "  };"
    "  return new Proxy(target, handler);"
    "})";
  JSValue factory = JS_Eval(ctx, code, strlen(code), "<process.env>", JS_EVAL_TYPE_GLOBAL);
  JSValue proxy = JS_UNDEFINED;
  if (!JS_IsException(factory)) {
    proxy = JS_Call(ctx, factory, JS_UNDEFINED, 1, &host);
    JS_FreeValue(ctx, factory);
  }
  JS_FreeValue(ctx, host);

  if (JS_IsException(proxy)) {
    return proxy;
  }

  /* Cache on the context global for a stable, per-context identity. */
  {
    JSValue global = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, global, "__jsrtEnvProxy", JS_DupValue(ctx, proxy));
    JS_FreeValue(ctx, global);
  }
  return proxy;
}

/* ---- Native helpers called from the Proxy traps ---- */

JSValue js_process_env_get(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)this_val;
  if (argc < 1 || !JS_IsString(argv[0])) return JS_UNDEFINED;
  const char* key = JS_ToCString(ctx, argv[0]);
  if (!key) return JS_EXCEPTION;
  JSValue v = env_get(ctx, key);
  JS_FreeCString(ctx, key);
  return v;
}

JSValue js_process_env_set(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)this_val;
  if (argc < 2) return JS_UNDEFINED;
  const char* key = JS_ToCString(ctx, argv[0]);
  const char* val = JS_ToCString(ctx, argv[1]);
  if (key && val) env_set(ctx, key, val);
  if (key) JS_FreeCString(ctx, key);
  if (val) JS_FreeCString(ctx, val);
  return JS_UNDEFINED;
}

JSValue js_process_env_del(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)this_val;
  if (argc < 1) return JS_UNDEFINED;
  const char* key = JS_ToCString(ctx, argv[0]);
  if (key) { env_del(key); JS_FreeCString(ctx, key); }
  return JS_UNDEFINED;
}

JSValue js_process_env_keys(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)this_val; (void)argc; (void)argv;
  return env_keys(ctx);
}

void jsrt_process_init_env(void) {
  /* Environment proxy is created lazily on first process.env access. */
}
