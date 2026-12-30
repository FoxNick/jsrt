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
 * [JSRT-ENV-TRIM] 外部 App 的终端初始化命令常写成 `export PHP_PATH = <path>`
 * （等号两边带空格）。一些 App 的初始化命令解析器会把 key/value 连同空格
 * 原样塞进进程环境，导致 key 变成 "PHP_PATH "（带尾空格）或 value 带前后
 * 空格，于是 process.env.PHP_PATH 读不到、路径 spawn 失败。
 *
 * 这里在 process.env 的 get/set 层对 key 和 value 做通用空白 trim。不做任何
 * 占位符/路径的硬编码展开：%APPFILES% 之类由 App 自己在 export 前展开成真实
 * 路径，jsrt 只忠实读取环境并做空白容错。
 */

/* 去掉字符串首尾的 ASCII 空白，返回原缓冲区内的子串（不分配）。 */
static const char* jsrt_trim(const char* s, size_t* out_len) {
  if (!s) { *out_len = 0; return s; }
  while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
  size_t n = strlen(s);
  while (n > 0 && (s[n-1] == ' ' || s[n-1] == '\t' || s[n-1] == '\r' || s[n-1] == '\n')) n--;
  *out_len = n;
  return s;
}

/* 同上，但只处理 s[0..len) 这段（用于 env 条目的 key 部分，不能以 strlen 计）。 */
static const char* jsrt_trim_len(const char* s, size_t len, size_t* out_len) {
  size_t i = 0, j = len;
  while (i < j && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) i++;
  while (j > i && (s[j-1] == ' ' || s[j-1] == '\t' || s[j-1] == '\r' || s[j-1] == '\n')) j--;
  *out_len = j - i;
  return s + i;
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
        size_t klen = 0;
        const char* kt = jsrt_trim_len(cur, (size_t)(eq - cur), &klen);
        if (klen) {
          JSValue k = JS_NewStringLen(ctx, kt, klen);
          JS_SetPropertyUint32(ctx, arr, idx++, k);
        }
      }
      cur += strlen(cur) + 1;
    }
    FreeEnvironmentStrings(env_strings);
  }
#else
  if (environ) {
    for (char** e = environ; *e; e++) {
      const char* eq = strchr(*e, '=');
      size_t rawlen = eq ? (size_t)(eq - *e) : strlen(*e);
      size_t klen = 0;
      const char* kt = jsrt_trim_len(*e, rawlen, &klen);
      if (klen) {
        JSValue k = JS_NewStringLen(ctx, kt, klen);
        JS_SetPropertyUint32(ctx, arr, idx++, k);
      }
    }
  }
#endif
  return arr;
}

/* 在进程环境里查 key（忽略 key 首尾空白）。某些 App 的初始化命令把
 * `export PHP_PATH = value` 的等号空格也写进 key，得到 "PHP_PATH "。直接
 * getenv("PHP_PATH") 会 miss，这里遍历环境做 trim 后的匹配。返回指向 value
 * 的指针，Win32 下写入 out_buf。 */
static const char* env_lookup_trimmed(const char* key, char* out_buf, size_t out_sz) {
  size_t klen = 0;
  const char* ktrim = jsrt_trim(key, &klen);
  if (klen == 0) return NULL;
#ifdef _WIN32
  /* 先按精确 key 试（绝大多数情况），再按 trim 后的 key 试。 */
  DWORD n = GetEnvironmentVariableA(ktrim, out_buf, (DWORD)out_sz);
  if (n > 0 && n < out_sz) return out_buf;
  LPCH env_strings = GetEnvironmentStrings();
  if (env_strings) {
    LPCH cur = env_strings;
    while (*cur) {
      char* eq = strchr(cur, '=');
      if (eq) {
        size_t eklen = 0;
        const char* ek = jsrt_trim_len(cur, (size_t)(eq - cur), &eklen);
        if (eklen == klen && strncmp(ek, ktrim, klen) == 0) {
          const char* val = eq + 1;
          size_t vlen = strlen(val);
          if (vlen >= out_sz) vlen = out_sz - 1;
          memcpy(out_buf, val, vlen);
          out_buf[vlen] = '\0';
          FreeEnvironmentStrings(env_strings);
          return out_buf;
        }
      }
      cur += strlen(cur) + 1;
    }
    FreeEnvironmentStrings(env_strings);
  }
  return NULL;
#else
  /* 精确匹配 */
  const char* v = getenv(ktrim);
  if (v) return v;
  /* trim 后匹配：遍历 environ，对 key 做 trim 比较 */
  if (environ) {
    for (char** e = environ; *e; e++) {
      const char* eq = strchr(*e, '=');
      if (!eq) continue;
      size_t eklen = 0;
      const char* ek = jsrt_trim_len(*e, (size_t)(eq - *e), &eklen);
      if (eklen == klen && strncmp(ek, ktrim, klen) == 0) {
        return eq + 1;
      }
    }
  }
  return NULL;
#endif
}

/* Read a single env var; undefined when unset. */
static JSValue env_get(JSContext* ctx, const char* key) {
#ifdef _WIN32
  char buf[32768];
  const char* v = env_lookup_trimmed(key, buf, sizeof(buf));
  if (!v) return JS_UNDEFINED;
#else
  const char* v = env_lookup_trimmed(key, NULL, 0);
  if (!v) return JS_UNDEFINED;
#endif
  /* value 首尾空白也 trim（export K= value 的空格） */
  size_t vlen = 0;
  const char* vt = jsrt_trim(v, &vlen);
  return JS_NewStringLen(ctx, vt, vlen);
}

static void env_set(JSContext* ctx, const char* key, const char* val) {
  (void)ctx;
  size_t klen = 0, vlen = 0;
  const char* k = jsrt_trim(key, &klen);
  const char* v = jsrt_trim(val, &vlen);
  char* kbuf = (char*)js_malloc(ctx, klen + 1);
  char* vbuf = (char*)js_malloc(ctx, vlen + 1);
  if (!kbuf || !vbuf) {
    if (kbuf) js_free(ctx, kbuf);
    if (vbuf) js_free(ctx, vbuf);
    return;
  }
  memcpy(kbuf, k, klen); kbuf[klen] = '\0';
  memcpy(vbuf, v, vlen); vbuf[vlen] = '\0';
#ifdef _WIN32
  _putenv_s(kbuf, vbuf);
#else
  setenv(kbuf, vbuf, 1);
#endif
  js_free(ctx, kbuf);
  js_free(ctx, vbuf);
}

static void env_del(const char* key) {
  size_t klen = 0;
  const char* k = jsrt_trim(key, &klen);
  char kbuf[4096];
  if (klen == 0 || klen >= sizeof(kbuf)) return;
  memcpy(kbuf, k, klen); kbuf[klen] = '\0';
#ifdef _WIN32
  _putenv_s(kbuf, "");
#else
  unsetenv(kbuf);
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

#ifndef _WIN32
/*
 * Some Android terminal wrappers pass environment entries with whitespace
 * around '=' (e.g. "LD_LIBRARY_PATH = /path"). getenv(), bionic's linker
 * and libuv's execvpe() only match exact keys, so those variables are
 * invisible to both JS and child processes. Normalize them once at startup
 * into the real C environ so env inheritance and dynamic linking work.
 */
void jsrt_process_init_env(void) {
  if (!environ) return;
  size_t count = 0;
  for (char** e = environ; *e; e++) count++;
  if (count == 0) return;

  /* Snapshot environ: setenv/unsetenv may realloc and shift environ. */
  char** snap = (char**)malloc(sizeof(char*) * count);
  if (!snap) return;
  size_t n = 0;
  for (char** e = environ; *e && n < count; e++) {
    snap[n] = strdup(*e);
    if (!snap[n]) break;
    n++;
  }

  for (size_t i = 0; i < n; i++) {
    const char* entry = snap[i];
    const char* eq = strchr(entry, '=');
    if (!eq) continue;
    size_t raw_klen = (size_t)(eq - entry);
    size_t klen = 0;
    const char* kt = jsrt_trim_len(entry, raw_klen, &klen);
    if (klen == 0 || klen == raw_klen) continue;
    size_t vlen = 0;
    const char* vt = jsrt_trim(eq + 1, &vlen);

    /* Remove the malformed key (with whitespace) before setting the
     * canonical one; setenv() never deletes the old malformed entry. */
    char* raw_key = (char*)malloc(raw_klen + 1);
    char* key = (char*)malloc(klen + 1);
    char* val = (char*)malloc(vlen + 1);
    if (!raw_key || !key || !val) {
      free(raw_key); free(key); free(val);
      continue;
    }
    memcpy(raw_key, entry, raw_klen); raw_key[raw_klen] = '\0';
    memcpy(key, kt, klen); key[klen] = '\0';
    memcpy(val, vt, vlen); val[vlen] = '\0';
    unsetenv(raw_key);
    setenv(key, val, 1);
    free(raw_key); free(key); free(val);
  }

  for (size_t i = 0; i < n; i++) free(snap[i]);
  free(snap);
}
#else
void jsrt_process_init_env(void) {
  /* Environment proxy is created lazily on first process.env access. */
}
#endif
