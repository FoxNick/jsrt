#include "navigator.h"
#include <quickjs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/utsname.h>
#include <unistd.h>
#endif

// Navigator implementation for WinterTC compliance
// Per WinterTC spec: globalThis.navigator.userAgent must be provided
// and conform to RFC 7231 structure

static __thread JSClassID JSRT_NavigatorClassID;

typedef struct {
  // Empty structure - userAgent is generated dynamically
  int _placeholder;
} JSRT_Navigator;

// ---------------------------------------------------------------------------
// Standard browser-like navigator properties (language, languages,
// hardwareConcurrency, deviceMemory, platform, onLine, vendor, product,
// appVersion, appName, appCodeName). These are derived from the environment
// (LANG, sysconf, uname) or hard-coded to the values browsers report.
// ---------------------------------------------------------------------------

// Returns the preferred language as a BCP-47 tag (e.g. "zh-CN", "en-US").
// Falls back to "en-US" when the LANG environment variable is unset, empty,
// or set to the C/POSIX locale.
static const char* jsrt_navigator_get_language(void) {
  static char buf[16];
  const char* lang = getenv("LANG");
  if (!lang || !*lang) {
    return "en-US";
  }
  size_t i = 0;
  while (lang[i] && i < sizeof(buf) - 1) {
    char c = lang[i];
    if (c == '.') {
      break;  // strip the codeset suffix (e.g. ".UTF-8")
    }
    if (c == '_') {
      c = '-';  // LANG uses underscores; BCP-47 uses hyphens
    }
    buf[i] = c;
    i++;
  }
  buf[i] = '\0';
  // The C/POSIX locales (and variants like "C.UTF-8") are not real languages;
  // fall back to en-US so navigator.language always returns a usable tag.
  if (i == 0 || strcmp(buf, "C") == 0 || strcmp(buf, "POSIX") == 0) {
    return "en-US";
  }
  return buf;
}

// Builds navigator.languages: [primaryTag, baseLanguage, "en"?]. For
// "zh-CN" this yields ["zh-CN", "zh", "en"]; for "en-US" it yields
// ["en-US", "en"].
static JSValue jsrt_navigator_build_languages(JSContext* ctx) {
  const char* lang = jsrt_navigator_get_language();
  JSValue arr = JS_NewArray(ctx);
  if (JS_IsException(arr)) {
    return JS_EXCEPTION;
  }
  uint32_t idx = 0;
  JS_SetPropertyUint32(ctx, arr, idx++, JS_NewString(ctx, lang));

  // Track whether "en" has already been added (either as the primary tag or
  // as the base language) so we don't append a duplicate fallback.
  bool added_en = (strcmp(lang, "en") == 0);

  // Add the base language (e.g. "zh" from "zh-CN") if it differs.
  const char* dash = strchr(lang, '-');
  if (dash) {
    char base[8];
    size_t base_len = (size_t)(dash - lang);
    if (base_len > 0 && base_len < sizeof(base)) {
      memcpy(base, lang, base_len);
      base[base_len] = '\0';
      // Only add if not identical to the full tag.
      if (strcmp(base, lang) != 0) {
        JS_SetPropertyUint32(ctx, arr, idx++, JS_NewString(ctx, base));
        if (strcmp(base, "en") == 0) {
          added_en = true;
        }
      }
    }
  }

  // Always include "en" as a fallback unless it was already added above.
  if (!added_en) {
    JS_SetPropertyUint32(ctx, arr, idx++, JS_NewString(ctx, "en"));
  }
  return arr;
}

// Returns the number of logical CPU cores available online.
static int jsrt_navigator_get_hardware_concurrency(void) {
#ifdef _SC_NPROCESSORS_ONLN
  long n = sysconf(_SC_NPROCESSORS_ONLN);
  if (n > 0) {
    return (int)n;
  }
#endif
  return 1;
}

// Returns a platform string in the format browsers expose. On Android this is
// "Android"; on Linux it is "Linux <machine>" (e.g. "Linux x86_64",
// "Linux aarch64"); on macOS it is "MacIntel".
static const char* jsrt_navigator_get_platform(void) {
#if defined(__ANDROID__)
  return "Android";
#elif defined(__linux__)
  // utsname.machine is at most 64 bytes on glibc; size the buffer to fit
  // "Linux " + machine + NUL comfortably.
  static char buf[80];
  struct utsname u;
  if (uname(&u) == 0) {
    snprintf(buf, sizeof(buf), "Linux %s", u.machine);
    return buf;
  }
  return "Linux x86_64";
#elif defined(__APPLE__)
  return "MacIntel";
#elif defined(_WIN32)
  return "Win32";
#else
  return "Linux x86_64";
#endif
}

// Helper function to get version from process.versions
static char* get_version_from_process(JSContext* ctx, const char* key) {
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue process = JS_GetPropertyStr(ctx, global, "process");
  JS_FreeValue(ctx, global);

  if (JS_IsUndefined(process)) {
    JS_FreeValue(ctx, process);
    return strdup("unknown");
  }

  JSValue versions = JS_GetPropertyStr(ctx, process, "versions");
  JS_FreeValue(ctx, process);

  if (JS_IsUndefined(versions)) {
    JS_FreeValue(ctx, versions);
    return strdup("unknown");
  }

  JSValue version_val = JS_GetPropertyStr(ctx, versions, key);
  JS_FreeValue(ctx, versions);

  if (JS_IsUndefined(version_val)) {
    JS_FreeValue(ctx, version_val);
    return strdup("unknown");
  }

  const char* version_str = JS_ToCString(ctx, version_val);
  JS_FreeValue(ctx, version_val);

  if (!version_str) {
    return strdup("unknown");
  }

  char* result = strdup(version_str);
  JS_FreeCString(ctx, version_str);
  return result;
}

// Build the user-agent string (malloc'd, caller frees). Used by both
// navigator.userAgent and navigator.appVersion.
static char* jsrt_navigator_build_user_agent(JSContext* ctx) {
  char* jsrt_version = get_version_from_process(ctx, "jsrt");
  char* quickjs_version = get_version_from_process(ctx, "quickjs");

  // If quickjs version is not in process.versions, use a fallback
  if (strcmp(quickjs_version, "unknown") == 0) {
    free(quickjs_version);
    quickjs_version = strdup("2024-01-13");  // QuickJS release date as version
  }

  // Format: jsrt/version (JavaScript Runtime) QuickJS/version
  size_t ua_len = strlen("jsrt/") + strlen(jsrt_version) +
                  strlen(" (JavaScript Runtime) QuickJS/") + strlen(quickjs_version) + 1;
  char* user_agent = malloc(ua_len);
  if (!user_agent) {
    free(jsrt_version);
    free(quickjs_version);
    return NULL;
  }

  snprintf(user_agent, ua_len, "jsrt/%s (JavaScript Runtime) QuickJS/%s", jsrt_version, quickjs_version);

  free(jsrt_version);
  free(quickjs_version);
  return user_agent;
}

// userAgent getter
static JSValue JSRT_NavigatorGetUserAgent(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Navigator* nav = JS_GetOpaque2(ctx, this_val, JSRT_NavigatorClassID);
  if (!nav)
    return JS_EXCEPTION;

  char* user_agent = jsrt_navigator_build_user_agent(ctx);
  if (!user_agent) {
    return JS_ThrowOutOfMemory(ctx);
  }
  JSValue result = JS_NewString(ctx, user_agent);
  free(user_agent);
  return result;
}

// appVersion getter - browsers return the userAgent string with the leading
// "Mozilla/" prefix stripped; the HTML spec simply says it must have the same
// value as userAgent for non-legacy user agents. We return the full user
// agent string.
static JSValue JSRT_NavigatorGetAppVersion(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Navigator* nav = JS_GetOpaque2(ctx, this_val, JSRT_NavigatorClassID);
  if (!nav)
    return JS_EXCEPTION;

  char* user_agent = jsrt_navigator_build_user_agent(ctx);
  if (!user_agent) {
    return JS_ThrowOutOfMemory(ctx);
  }
  JSValue result = JS_NewString(ctx, user_agent);
  free(user_agent);
  return result;
}

// language getter
static JSValue JSRT_NavigatorGetLanguage(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Navigator* nav = JS_GetOpaque2(ctx, this_val, JSRT_NavigatorClassID);
  if (!nav)
    return JS_EXCEPTION;
  return JS_NewString(ctx, jsrt_navigator_get_language());
}

// languages getter
static JSValue JSRT_NavigatorGetLanguages(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Navigator* nav = JS_GetOpaque2(ctx, this_val, JSRT_NavigatorClassID);
  if (!nav)
    return JS_EXCEPTION;
  return jsrt_navigator_build_languages(ctx);
}

// hardwareConcurrency getter
static JSValue JSRT_NavigatorGetHardwareConcurrency(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Navigator* nav = JS_GetOpaque2(ctx, this_val, JSRT_NavigatorClassID);
  if (!nav)
    return JS_EXCEPTION;
  return JS_NewInt32(ctx, jsrt_navigator_get_hardware_concurrency());
}

// deviceMemory getter - browsers report a rounded-down power of two with a
// minimum of 1. We cannot query the real amount portably, so report the
// browser minimum (8) to match common desktop behaviour.
static JSValue JSRT_NavigatorGetDeviceMemory(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Navigator* nav = JS_GetOpaque2(ctx, this_val, JSRT_NavigatorClassID);
  if (!nav)
    return JS_EXCEPTION;
  return JS_NewFloat64(ctx, 8.0);
}

// platform getter
static JSValue JSRT_NavigatorGetPlatform(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Navigator* nav = JS_GetOpaque2(ctx, this_val, JSRT_NavigatorClassID);
  if (!nav)
    return JS_EXCEPTION;
  return JS_NewString(ctx, jsrt_navigator_get_platform());
}

// onLine getter - always true (no network connectivity tracking).
static JSValue JSRT_NavigatorGetOnLine(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Navigator* nav = JS_GetOpaque2(ctx, this_val, JSRT_NavigatorClassID);
  if (!nav)
    return JS_EXCEPTION;
  return JS_NewBool(ctx, true);
}

// vendor getter - the standard value reported by Chromium-based browsers.
static JSValue JSRT_NavigatorGetVendor(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Navigator* nav = JS_GetOpaque2(ctx, this_val, JSRT_NavigatorClassID);
  if (!nav)
    return JS_EXCEPTION;
  return JS_NewString(ctx, "Google Inc.");
}

// product getter - the standard historical value retained by all browsers.
static JSValue JSRT_NavigatorGetProduct(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Navigator* nav = JS_GetOpaque2(ctx, this_val, JSRT_NavigatorClassID);
  if (!nav)
    return JS_EXCEPTION;
  return JS_NewString(ctx, "Gecko");
}

// appName getter - the standard historical value ("Netscape").
static JSValue JSRT_NavigatorGetAppName(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Navigator* nav = JS_GetOpaque2(ctx, this_val, JSRT_NavigatorClassID);
  if (!nav)
    return JS_EXCEPTION;
  return JS_NewString(ctx, "Netscape");
}

// appCodeName getter - the standard historical value ("Mozilla").
static JSValue JSRT_NavigatorGetAppCodeName(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Navigator* nav = JS_GetOpaque2(ctx, this_val, JSRT_NavigatorClassID);
  if (!nav)
    return JS_EXCEPTION;
  return JS_NewString(ctx, "Mozilla");
}

// Navigator finalizer
static void JSRT_NavigatorFinalizer(JSRuntime* rt, JSValue obj) {
  JSRT_Navigator* nav = JS_GetOpaque(obj, JSRT_NavigatorClassID);
  if (nav) {
    free(nav);
  }
}

// Navigator class definition
static JSClassDef JSRT_NavigatorClass = {
    "Navigator",
    .finalizer = JSRT_NavigatorFinalizer,
};

JSValue jsrt_init_module_navigator(JSContext* ctx) {
  // Register Navigator class
  JS_NewClassID(&JSRT_NavigatorClassID);
  JS_NewClass(JS_GetRuntime(ctx), JSRT_NavigatorClassID, &JSRT_NavigatorClass);

  // Create Navigator instance
  JSRT_Navigator* nav = malloc(sizeof(JSRT_Navigator));
  if (!nav) {
    return JS_EXCEPTION;
  }

  // Navigator structure is minimal - userAgent is generated dynamically
  nav->_placeholder = 0;

  JSValue navigator_obj = JS_NewObjectClass(ctx, JSRT_NavigatorClassID);
  JS_SetOpaque(navigator_obj, nav);

  // Add userAgent property
  JS_DefinePropertyGetSet(ctx, navigator_obj, JS_NewAtom(ctx, "userAgent"),
                          JS_NewCFunction(ctx, JSRT_NavigatorGetUserAgent, "get userAgent", 0), JS_UNDEFINED,
                          JS_PROP_CONFIGURABLE);

  // Standard browser navigator properties.
  JS_DefinePropertyGetSet(ctx, navigator_obj, JS_NewAtom(ctx, "language"),
                          JS_NewCFunction(ctx, JSRT_NavigatorGetLanguage, "get language", 0), JS_UNDEFINED,
                          JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, navigator_obj, JS_NewAtom(ctx, "languages"),
                          JS_NewCFunction(ctx, JSRT_NavigatorGetLanguages, "get languages", 0), JS_UNDEFINED,
                          JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, navigator_obj, JS_NewAtom(ctx, "hardwareConcurrency"),
                          JS_NewCFunction(ctx, JSRT_NavigatorGetHardwareConcurrency, "get hardwareConcurrency", 0),
                          JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, navigator_obj, JS_NewAtom(ctx, "platform"),
                          JS_NewCFunction(ctx, JSRT_NavigatorGetPlatform, "get platform", 0), JS_UNDEFINED,
                          JS_PROP_CONFIGURABLE);

  // [node-compat] 精准剥离浏览器专属私有扩展：Node.js 的 navigator 只有
  // userAgent / hardwareConcurrency / language / platform（+ languages 供兼容）。
  // deviceMemory / onLine / vendor / product / appVersion / appName / appCodeName
  // 均为浏览器/Bun 私有，Node 标准不提供，予以剥离。getter 函数本体保留（无副作用，
  // 仅不再挂载到 navigator），便于日后需要浏览器模式时恢复。
#ifndef JSRT_NAVIGATOR_BROWSER_MODE
  // 精简模式：以上 7 个属性不挂载。
#else
  JS_DefinePropertyGetSet(ctx, navigator_obj, JS_NewAtom(ctx, "deviceMemory"),
                          JS_NewCFunction(ctx, JSRT_NavigatorGetDeviceMemory, "get deviceMemory", 0), JS_UNDEFINED,
                          JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, navigator_obj, JS_NewAtom(ctx, "onLine"),
                          JS_NewCFunction(ctx, JSRT_NavigatorGetOnLine, "get onLine", 0), JS_UNDEFINED,
                          JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, navigator_obj, JS_NewAtom(ctx, "vendor"),
                          JS_NewCFunction(ctx, JSRT_NavigatorGetVendor, "get vendor", 0), JS_UNDEFINED,
                          JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, navigator_obj, JS_NewAtom(ctx, "product"),
                          JS_NewCFunction(ctx, JSRT_NavigatorGetProduct, "get product", 0), JS_UNDEFINED,
                          JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, navigator_obj, JS_NewAtom(ctx, "appVersion"),
                          JS_NewCFunction(ctx, JSRT_NavigatorGetAppVersion, "get appVersion", 0), JS_UNDEFINED,
                          JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, navigator_obj, JS_NewAtom(ctx, "appName"),
                          JS_NewCFunction(ctx, JSRT_NavigatorGetAppName, "get appName", 0), JS_UNDEFINED,
                          JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, navigator_obj, JS_NewAtom(ctx, "appCodeName"),
                          JS_NewCFunction(ctx, JSRT_NavigatorGetAppCodeName, "get appCodeName", 0), JS_UNDEFINED,
                          JS_PROP_CONFIGURABLE);
#endif

  return navigator_obj;
}

// Runtime setup function
void JSRT_RuntimeSetupNavigator(JSRT_Runtime* rt) {
  JSValue navigator = jsrt_init_module_navigator(rt->ctx);
  if (JS_IsException(navigator)) {
    JS_ThrowInternalError(rt->ctx, "Failed to initialize navigator");
    return;
  }

  // Set as global navigator property
  JS_SetPropertyStr(rt->ctx, rt->global, "navigator", navigator);
}