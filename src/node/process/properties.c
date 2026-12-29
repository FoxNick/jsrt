#include <stdlib.h>
#include <string.h>
#include "../../util/debug.h"
#include "process.h"
#include "process_state.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

// Global variables for process properties
//
// process.execPath and process.title are PROCESS-wide in Node: setting the
// title from a worker renames the whole process, and every thread observes it.
// They stay process-global here, but behind a mutex: the unsynchronised
// free()+strdup() pair in the title setter raced across worker threads and
// corrupted the heap ("double free or corruption (fasttop)", SIGABRT, 3/3).
// Cleanup deliberately does NOT free them - a runtime teardown must not
// invalidate a value another runtime is still reading.
//
// process.exitCode is per-runtime (see process_state.h): a worker setting it
// must not change what the main thread's process.exit() uses.
static char* g_exec_path = NULL;
static char* g_process_title = NULL;
static uv_mutex_t g_props_mutex;
static uv_once_t g_props_mutex_once = UV_ONCE_INIT;

static void props_mutex_init(void) {
  uv_mutex_init(&g_props_mutex);
}

static void props_lock(void) {
  uv_once(&g_props_mutex_once, props_mutex_init);
  uv_mutex_lock(&g_props_mutex);
}

static void props_unlock(void) {
  uv_mutex_unlock(&g_props_mutex);
}

// Helper function to get executable path (platform-specific)
static const char* get_executable_path(void) {
  props_lock();
  if (g_exec_path) {
    const char* found = g_exec_path;
    props_unlock();
    return found;
  }

  static char buf[4096];
  ssize_t len = 0;

#ifdef __ANDROID__
  // Android: /proc/self/exe points to app_process64 or the host app, not jsrt.
  // Skip it and use argv[0] instead, which is more reliable on Android.
  (void)len;  // suppress unused warning
#elif defined(__linux__)
  // Linux: read /proc/self/exe
  len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (len > 0) {
    buf[len] = '\0';
    g_exec_path = strdup(buf);
    props_unlock();
    return g_exec_path;
  }
#elif defined(__APPLE__)
  // macOS: use _NSGetExecutablePath
  uint32_t size = sizeof(buf);
  if (_NSGetExecutablePath(buf, &size) == 0) {
    g_exec_path = strdup(buf);
    props_unlock();
    return g_exec_path;
  }
#elif defined(_WIN32)
  // Windows: use GetModuleFileName
  DWORD result = GetModuleFileNameA(NULL, buf, sizeof(buf));
  if (result > 0 && result < sizeof(buf)) {
    buf[result] = '\0';
    g_exec_path = strdup(buf);
    props_unlock();
    return g_exec_path;
  }
#endif

  props_unlock();

  // Fallback to argv[0]
  extern char** jsrt_argv;
  if (jsrt_argv && jsrt_argv[0]) {
    return jsrt_argv[0];
  }

  return "jsrt";
}

// process.execPath getter
JSValue js_process_get_execPath(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  const char* path = get_executable_path();
  return JS_NewString(ctx, path);
}

// process.execArgv getter
JSValue js_process_get_execArgv(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // For now, return empty array (jsrt doesn't have Node-specific flags yet)
  // TODO: Parse flags like --inspect, --max-old-space-size when implemented
  JSValue arr = JS_NewArray(ctx);
  return arr;
}

// process.exitCode getter
JSValue js_process_get_exitCode(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRTProcessState* st = jsrt_process_state_get(ctx);
  if (!st || !st->exit_code_set) {
    return JS_UNDEFINED;
  }
  return JS_NewInt32(ctx, st->exit_code);
}

// process.exitCode setter
JSValue js_process_set_exitCode(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRTProcessState* st = jsrt_process_state_get(ctx);
  if (!st) {
    return JS_ThrowInternalError(ctx, "process state unavailable");
  }

  if (argc < 1) {
    st->exit_code_set = 0;
    return JS_UNDEFINED;
  }

  if (JS_IsUndefined(argv[0]) || JS_IsNull(argv[0])) {
    st->exit_code_set = 0;
    return JS_UNDEFINED;
  }

  int32_t code;
  if (JS_ToInt32(ctx, &code, argv[0]) < 0) {
    return JS_EXCEPTION;
  }

  st->exit_code = code;
  st->exit_code_set = 1;
  return JS_UNDEFINED;
}

// process.title getter
JSValue js_process_get_title(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  char* title = NULL;
  props_lock();
  if (g_process_title) {
    title = strdup(g_process_title);
  }
  props_unlock();

  if (title) {
    JSValue v = JS_NewString(ctx, title);
    free(title);
    return v;
  }
  // Default to executable name
  return JS_NewString(ctx, get_executable_path());
}

// process.title setter
JSValue js_process_set_title(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_UNDEFINED;
  }

  const char* title = JS_ToCString(ctx, argv[0]);
  if (!title) {
    return JS_EXCEPTION;
  }

  // Build the copy outside the lock; only the pointer swap is serialised.
  char* copy = strdup(title);
  JS_FreeCString(ctx, title);
  if (!copy) {
    return JS_ThrowOutOfMemory(ctx);
  }

  props_lock();
  char* old = g_process_title;
  g_process_title = copy;
  props_unlock();
  free(old);

  // TODO: Actually set process title using prctl (Linux) or setproctitle (BSD/macOS)
  // For now, just store the value

  return JS_UNDEFINED;
}

// process.config getter (stub - returns empty object)
JSValue js_process_get_config(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue config = JS_NewObject(ctx);
  // TODO: Populate with build configuration
  // For now, return empty object
  return config;
}

// process.release getter
JSValue js_process_get_release(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue release = JS_NewObject(ctx);

  // Basic release information
  JS_SetPropertyStr(ctx, release, "name", JS_NewString(ctx, "jsrt"));

  // Get jsrt version from compile-time definition
#ifdef JSRT_VERSION
  JS_SetPropertyStr(ctx, release, "version", JS_NewString(ctx, JSRT_VERSION));
#else
  JS_SetPropertyStr(ctx, release, "version", JS_NewString(ctx, "unknown"));
#endif

  return release;
}

// process.features getter
JSValue js_process_get_features(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue features = JS_NewObject(ctx);

  // Feature detection
  JS_SetPropertyStr(ctx, features, "debug",
                    JS_NewBool(ctx,
#ifdef DEBUG
                               1
#else
                               0
#endif
                               ));

  JS_SetPropertyStr(ctx, features, "uv", JS_NewBool(ctx, 1));    // Always have libuv
  JS_SetPropertyStr(ctx, features, "ipv6", JS_NewBool(ctx, 1));  // Assume IPv6 support
  JS_SetPropertyStr(ctx, features, "tls", JS_NewBool(ctx, 1));   // Have TLS support

  return features;
}

// Get exit code for process.exit() to use
int jsrt_process_get_exit_code_internal(JSContext* ctx) {
  JSRTProcessState* st = jsrt_process_state_get(ctx);
  return (st && st->exit_code_set) ? st->exit_code : 0;
}

// Set the process exit code from C (no JS involvement). Used by the runtime
// when an uncaught exception was not handled: Node exits with code 1 in that
// case, and the code must be visible both to process.exitCode and to the
// OS exit status.
void jsrt_process_set_exit_code_internal(JSContext* ctx, int code) {
  JSRTProcessState* st = jsrt_process_state_get(ctx);
  if (!st) {
    return;
  }
  if (st->exit_code_set) {
    return;  /* an explicit user choice (process.exitCode = N) wins */
  }
  st->exit_code = (int32_t)code;
  st->exit_code_set = 1;
}

const char* jsrt_process_get_exec_path_internal(void) {
  return get_executable_path();
}

// Initialization function
void jsrt_process_init_properties(void) {
  // Pre-cache executable path at startup
  get_executable_path();

  JSRT_Debug("Process properties module initialized");
}

// Cleanup function
void jsrt_process_cleanup_properties(void) {
  // process.execPath / process.title are process-wide and intentionally NOT
  // released here: every runtime teardown (each worker included) calls this,
  // and freeing them would leave the other runtimes reading freed memory.
  // They live until process exit.
}
