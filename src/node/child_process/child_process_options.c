#include <string.h>
#include "../../util/debug.h"
#include "child_process_internal.h"

// Helper to convert JS array to NULL-terminated string array
static char** js_array_to_string_array(JSContext* ctx, JSValue arr) {
  if (!JS_IsArray(ctx, arr)) {
    return NULL;
  }

  JSValue length_val = JS_GetPropertyStr(ctx, arr, "length");
  uint32_t length;
  if (JS_ToUint32(ctx, &length, length_val)) {
    JS_FreeValue(ctx, length_val);
    return NULL;
  }
  JS_FreeValue(ctx, length_val);

  // Allocate with the system allocator: ownership of this array is transferred
  // to the ChildProcess and released by free_string_array() (system free()) in
  // the finalizer. Mixing with js_malloc/js_free corrupts the heap.
  char** result = malloc(sizeof(char*) * (length + 1));
  if (!result) {
    return NULL;
  }

  for (uint32_t i = 0; i < length; i++) {
    JSValue item = JS_GetPropertyUint32(ctx, arr, i);
    const char* str = JS_ToCString(ctx, item);
    JS_FreeValue(ctx, item);

    if (!str) {
      // Cleanup on error
      for (uint32_t j = 0; j < i; j++) {
        free(result[j]);
      }
      free(result);
      return NULL;
    }

    result[i] = strdup(str);
    JS_FreeCString(ctx, str);
  }

  result[length] = NULL;
  return result;
}

// Helper to convert JS object to environment array
static char** js_object_to_env_array(JSContext* ctx, JSValue env_obj) {
  if (JS_IsUndefined(env_obj) || JS_IsNull(env_obj)) {
    return NULL;
  }

  // Get all property names
  JSPropertyEnum* props;
  uint32_t prop_count;

  if (JS_GetOwnPropertyNames(ctx, &props, &prop_count, env_obj, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY)) {
    return NULL;
  }

  // Allocate with the system allocator (see js_array_to_string_array note).
  char** result = malloc(sizeof(char*) * (prop_count + 1));
  if (!result) {
    js_free(ctx, props);
    return NULL;
  }

  for (uint32_t i = 0; i < prop_count; i++) {
    JSValue key_val = JS_AtomToString(ctx, props[i].atom);
    JSValue val = JS_GetProperty(ctx, env_obj, props[i].atom);

    const char* key = JS_ToCString(ctx, key_val);
    const char* value = JS_ToCString(ctx, val);

    if (key && value) {
      size_t len = strlen(key) + strlen(value) + 2;  // "KEY=VALUE\0"
      result[i] = malloc(len);
      snprintf(result[i], len, "%s=%s", key, value);
    } else {
      result[i] = NULL;
    }

    if (key)
      JS_FreeCString(ctx, key);
    if (value)
      JS_FreeCString(ctx, value);
    JS_FreeValue(ctx, key_val);
    JS_FreeValue(ctx, val);
  }

  result[prop_count] = NULL;

  for (uint32_t i = 0; i < prop_count; i++) {
    JS_FreeAtom(ctx, props[i].atom);
  }
  js_free(ctx, props);

  return result;
}

// Parse spawn options from JavaScript object
int parse_spawn_options(JSContext* ctx, JSValueConst options_obj, JSChildProcessOptions* options) {
  memset(options, 0, sizeof(*options));

  // Set defaults
  options->uid = -1;
  options->gid = -1;
  options->stdio_count = 3;           // stdin, stdout, stderr
  options->max_buffer = 1024 * 1024;  // 1MB default
  options->kill_signal = "SIGTERM";

  if (JS_IsUndefined(options_obj) || JS_IsNull(options_obj)) {
    return 0;  // No options is okay, use defaults
  }

  if (!JS_IsObject(options_obj)) {
    JS_ThrowTypeError(ctx, "options must be an object");
    return -1;
  }

  // Parse cwd
  JSValue cwd_val = JS_GetPropertyStr(ctx, options_obj, "cwd");
  if (!JS_IsUndefined(cwd_val) && !JS_IsNull(cwd_val)) {
    const char* cwd = JS_ToCString(ctx, cwd_val);
    if (cwd) {
      options->cwd = cwd;  // Store pointer, will be freed by caller
    }
  }
  JS_FreeValue(ctx, cwd_val);

  // Parse env
  JSValue env_val = JS_GetPropertyStr(ctx, options_obj, "env");
  if (!JS_IsUndefined(env_val) && !JS_IsNull(env_val)) {
    options->env = js_object_to_env_array(ctx, env_val);
  }
  JS_FreeValue(ctx, env_val);

  // Parse uid (POSIX only)
  JSValue uid_val = JS_GetPropertyStr(ctx, options_obj, "uid");
  if (!JS_IsUndefined(uid_val)) {
    int32_t uid;
    if (!JS_ToInt32(ctx, &uid, uid_val)) {
      options->uid = uid;
    }
  }
  JS_FreeValue(ctx, uid_val);

  // Parse gid (POSIX only)
  JSValue gid_val = JS_GetPropertyStr(ctx, options_obj, "gid");
  if (!JS_IsUndefined(gid_val)) {
    int32_t gid;
    if (!JS_ToInt32(ctx, &gid, gid_val)) {
      options->gid = gid;
    }
  }
  JS_FreeValue(ctx, gid_val);

  // Parse detached
  JSValue detached_val = JS_GetPropertyStr(ctx, options_obj, "detached");
  if (JS_IsBool(detached_val)) {
    options->detached = JS_ToBool(ctx, detached_val);
  }
  JS_FreeValue(ctx, detached_val);

  // Parse windowsHide
  JSValue windows_hide_val = JS_GetPropertyStr(ctx, options_obj, "windowsHide");
  if (JS_IsBool(windows_hide_val)) {
    options->windows_hide = JS_ToBool(ctx, windows_hide_val);
  }
  JS_FreeValue(ctx, windows_hide_val);

  // Parse shell
  JSValue shell_val = JS_GetPropertyStr(ctx, options_obj, "shell");
  if (JS_IsBool(shell_val)) {
    if (JS_ToBool(ctx, shell_val)) {
#ifdef _WIN32
      options->shell = "cmd.exe";
#else
      options->shell = "/bin/sh";
#endif
    }
  } else if (JS_IsString(shell_val)) {
    const char* shell = JS_ToCString(ctx, shell_val);
    if (shell) {
      options->shell = shell;
    }
  }
  JS_FreeValue(ctx, shell_val);

  // Parse timeout
  JSValue timeout_val = JS_GetPropertyStr(ctx, options_obj, "timeout");
  if (!JS_IsUndefined(timeout_val)) {
    int64_t timeout;
    if (!JS_ToInt64(ctx, &timeout, timeout_val)) {
      options->timeout = timeout;
    }
  }
  JS_FreeValue(ctx, timeout_val);

  // Parse maxBuffer
  JSValue max_buffer_val = JS_GetPropertyStr(ctx, options_obj, "maxBuffer");
  if (!JS_IsUndefined(max_buffer_val)) {
    int64_t max_buffer;
    if (!JS_ToInt64(ctx, &max_buffer, max_buffer_val)) {
      options->max_buffer = max_buffer;
    }
  }
  JS_FreeValue(ctx, max_buffer_val);

  // Parse killSignal
  JSValue kill_signal_val = JS_GetPropertyStr(ctx, options_obj, "killSignal");
  if (JS_IsString(kill_signal_val)) {
    const char* signal = JS_ToCString(ctx, kill_signal_val);
    if (signal) {
      options->kill_signal = signal;
    }
  }
  JS_FreeValue(ctx, kill_signal_val);

  // Parse stdio configuration
  JSValue stdio_val = JS_GetPropertyStr(ctx, options_obj, "stdio");
  if (!JS_IsUndefined(stdio_val) && JS_IsArray(ctx, stdio_val)) {
    JSValue length_val = JS_GetPropertyStr(ctx, stdio_val, "length");
    uint32_t length;
    if (!JS_ToUint32(ctx, &length, length_val)) {
      // Limit to 4 (stdin, stdout, stderr, ipc)
      if (length > 4) {
        length = 4;
      }
      options->stdio_count = length;

      // Parse each stdio element
      for (uint32_t i = 0; i < length; i++) {
        JSValue item = JS_GetPropertyUint32(ctx, stdio_val, i);

        if (JS_IsString(item)) {
          const char* mode = JS_ToCString(ctx, item);
          if (mode) {
            // Store the mode string in the stdio container's data field temporarily
            // We'll use this in setup_stdio_pipes() to configure properly
            if (strcmp(mode, "inherit") == 0) {
              options->stdio[i].flags = UV_INHERIT_FD;
              // Set fd to the corresponding parent fd (0=stdin, 1=stdout, 2=stderr)
              options->stdio[i].data.fd = i;
            } else if (strcmp(mode, "pipe") == 0) {
              options->stdio[i].flags = UV_CREATE_PIPE;
              // Will be set up in setup_stdio_pipes()
            } else if (strcmp(mode, "ignore") == 0) {
              options->stdio[i].flags = UV_IGNORE;
            } else if (strcmp(mode, "ipc") == 0) {
              // IPC will be handled specially in setup_stdio_pipes()
              options->stdio[i].flags = UV_CREATE_PIPE;
            }
            JS_FreeCString(ctx, mode);
          }
        } else if (JS_IsNumber(item)) {
          /* Node.js semantics: a numeric fd element means "inherit this
           * parent fd" (uv_spawn UV_INHERIT_FD). Used by code like
           * spawn(cmd, argv, { stdio: ['ignore', logFd, logFd] }) where
           * logFd = fs.openSync(...) — the sing-box kernel logger in caidou
           * relies on this; previously the number was silently ignored and
           * the child wrote nowhere. */
          int32_t inherit_fd = -1;
          if (!JS_ToInt32(ctx, &inherit_fd, item) && inherit_fd >= 0) {
            options->stdio[i].flags = UV_INHERIT_FD;
            options->stdio[i].data.fd = inherit_fd;
          }
        }

        JS_FreeValue(ctx, item);
      }
    }
    JS_FreeValue(ctx, length_val);
  } else {
    // No stdio specified - default to pipe for spawn (Node.js default behavior)
    // Note: fork() explicitly sets stdio to ['inherit', 'inherit', 'inherit', 'ipc']
    for (int i = 0; i < 3; i++) {
      options->stdio[i].flags = UV_CREATE_PIPE;
      // Will be set up in setup_stdio_pipes()
    }
  }
  JS_FreeValue(ctx, stdio_val);

  return 0;
}

// Free spawn options
// Note: `ctx` is required because the options may hold strings obtained via
// JS_ToCString(), which must be released with JS_FreeCString(ctx, ...) using a
// valid JSContext*. Passing NULL would crash/leak.
void free_spawn_options(JSContext* ctx, JSChildProcessOptions* options) {
  if (!options) {
    return;
  }

  if (options->cwd) {
    JS_FreeCString(ctx, options->cwd);
  }

  if (options->env) {
    // env array is allocated with malloc/strdup (js_array_to_string_array /
    // js_object_to_env_array use the system allocator so that it matches
    // free_string_array() in the ChildProcess finalizer, which owns env after
    // spawn transfers it). Release with free(), NOT js_free().
    for (int i = 0; options->env[i]; i++) {
      free(options->env[i]);
    }
    free(options->env);
  }

  // Compare by content, not pointer identity: the defaults are string literals while
  // user-provided values come from JS_ToCString() and must be freed with JS_FreeCString().
  if (options->shell && strcmp(options->shell, "/bin/sh") != 0 && strcmp(options->shell, "cmd.exe") != 0) {
    JS_FreeCString(ctx, options->shell);
  }

  if (options->kill_signal && strcmp(options->kill_signal, "SIGTERM") != 0) {
    JS_FreeCString(ctx, options->kill_signal);
  }
}
