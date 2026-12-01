#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>
#include "process.h"

#ifdef _WIN32
#include <windows.h>
#else
extern char** environ;
#include <unistd.h>
#endif

/*
 * [JSRT-ENV-EXPAND] Android/独立部署时，外部 App 常把辅助二进制（php 等）与
 * jsrt 放在同一目录，并用 %APPFILES%/bin/php 之类的占位符指向它。这些占位符
 * （%VAR% 是 Windows 风格，shell 不会展开）原样传到 process.env 后，JS 层
 * 的 prepareBinary 会当成真实路径检查存在性而失败。
 *
 * 这里在 process.env 读取时展开这类占位符：
 *   %APPFILES% / ${APPFILES} / $APPFILES  -> jsrt 二进制目录
 *   %APPDIR%   / ${APPDIR}   / $APPDIR    -> jsrt 二进制目录
 * 展开后若整条路径不存在，自动再试一层（占位符展开为 jsrt 目录的父目录），
 * 以兼容 "%APPFILES%/bin/php" 中 APPFILES 实际指向 bin 父目录的写法。
 * 只对包含路径分隔符的值做处理，普通环境变量完全不受影响。
 */
static int jsrt_path_exists(const char* p) {
  if (!p || !*p) return 0;
  struct stat st;
  return stat(p, &st) == 0;
}

/* dirname 的轻量实现（写回 buf）。 */
static void jsrt_dirname(const char* path, char* out, size_t outsz) {
  const char* slash = NULL;
  for (const char* p = path; *p; p++) {
    if (*p == '/' || *p == '\\') slash = p;
  }
  if (!slash || slash == path) {
    snprintf(out, outsz, ".");
  } else {
    size_t n = (size_t)(slash - path);
    if (n >= outsz) n = outsz - 1;
    memcpy(out, path, n);
    out[n] = '\0';
  }
}

/* 把 value 中的占位符替换为 repl，结果写入 out。返回是否发生了替换。 */
static int expand_placeholder(const char* value, const char* repl, char* out, size_t outsz) {
  static const char* TOKENS[] = {
    "%APPFILES%", "${APPFILES}", "$APPFILES",
    "%APPDIR%", "${APPDIR}", "$APPDIR", NULL
  };
  int replaced = 0;
  const char* src = value;
  size_t olen = 0;
  while (*src) {
    int matched = 0;
    for (int i = 0; TOKENS[i]; i++) {
      size_t tl = strlen(TOKENS[i]);
      if (strncmp(src, TOKENS[i], tl) == 0) {
        size_t rl = strlen(repl);
        if (olen + rl >= outsz) rl = outsz - olen - 1;
        memcpy(out + olen, repl, rl);
        olen += rl;
        src += tl;
        matched = 1;
        replaced = 1;
        break;
      }
    }
    if (!matched) {
      if (olen + 1 >= outsz) break;
      out[olen++] = *src++;
    }
  }
  out[olen] = '\0';
  return replaced;
}

/* 展开环境变量值中的 APPFILES/APPDIR 占位符。
 * 返回新分配的 JS 字符串；无占位符/未变化时返回 JS_UNDEFINED（调用方据此回退原值）。 */
static JSValue jsrt_expand_env_value(JSContext* ctx, const char* value) {
  if (!value || !*value) return JS_UNDEFINED;
  int has_path = strchr(value, '/') != NULL || strchr(value, '\\') != NULL;
  if (!has_path) return JS_UNDEFINED;

  const char* exec_path = jsrt_process_get_exec_path_internal();
  if (!exec_path || !*exec_path) return JS_UNDEFINED;

  char exec_dir[4096];
  char exec_parent[4096];
  jsrt_dirname(exec_path, exec_dir, sizeof(exec_dir));
  jsrt_dirname(exec_dir, exec_parent, sizeof(exec_parent));

  char cand1[8192], cand2[8192];
  int r1 = expand_placeholder(value, exec_dir, cand1, sizeof(cand1));
  if (!r1) return JS_UNDEFINED;  /* 无已知占位符，原样返回 */

  /* 首选：占位符 = jsrt 目录 */
  if (jsrt_path_exists(cand1)) return JS_NewString(ctx, cand1);

  /* 次选：占位符 = jsrt 父目录（兼容 %APPFILES%/bin/php 中 bin = jsrt 目录） */
  expand_placeholder(value, exec_parent, cand2, sizeof(cand2));
  if (jsrt_path_exists(cand2)) return JS_NewString(ctx, cand2);

  /* 再次选：忽略中间目录层级，直接在 jsrt 目录找 basename
   * （真机上 php 与 jsrt 同目录，%APPFILES%/bin/php 的 bin 只是路径装饰） */
  {
    const char* base = strrchr(value, '/');
    if (!base) base = strrchr(value, '\\');
    if (base) {
      base++;  /* 跳过分隔符 */
      char cand3[8192];
      snprintf(cand3, sizeof(cand3), "%s/%s", exec_dir, base);
      if (jsrt_path_exists(cand3)) {
        JSRT_Debug("[env-expand] fallback to jsrt dir basename: %s", cand3);
        return JS_NewString(ctx, cand3);
      }
    }
  }

  /* 都没命中：仍返回首选展开值，至少去掉了占位符 */
  return JS_NewString(ctx, cand1);
}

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
  {
    JSValue expanded = jsrt_expand_env_value(ctx, buf);
    if (!JS_IsUndefined(expanded)) return expanded;
  }
  return JS_NewStringLen(ctx, buf, n);
#else
  const char* v = getenv(key);
  if (!v) return JS_UNDEFINED;
  {
    JSValue expanded = jsrt_expand_env_value(ctx, v);
    if (!JS_IsUndefined(expanded)) return expanded;
  }
  return JS_NewString(ctx, v);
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
