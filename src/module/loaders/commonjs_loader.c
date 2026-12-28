/**
 * CommonJS Module Loader Implementation
 */

#include "commonjs_loader.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "../../node/module/compile_cache.h"
#include "../../node/node_modules.h"
#include "../../runtime.h"  // For JSRT_Runtime
#include "babel_loader.h"

// Include hooks for load hook execution
#ifdef JSRT_NODE_COMPAT
#include "../../node/module/hooks.h"
#include "../../node/module/module_api.h"
#include "../../util/file.h"  // For JSRT_ReadFileResult

// Forward declaration for hook result conversion
JSRT_ReadFileResult jsrt_hook_result_to_file_result(JSRTHookLoadResult* hook_result);
#endif

#include "../core/module_cache.h"
#include "../core/module_loader.h"
#include "../protocols/protocol_dispatcher.h"
#include "../resolver/path_resolver.h"
#include "../resolver/path_util.h"
#include "../util/module_debug.h"
#include "../util/module_errors.h"

/* The shared require.cache object for this loader (defined below). */
static JSValue jsrt_commonjs_require_cache(JSContext* ctx, JSRT_ModuleLoader* loader);

// Loading stack for circular dependency detection
#define MAX_LOADING_DEPTH 100

typedef struct {
  char* paths[MAX_LOADING_DEPTH];
  JSValue modules[MAX_LOADING_DEPTH];  // module objects for circular dependency support
  int count;
} LoadingStack;

static LoadingStack loading_stack = {{NULL}, {{0}}, 0};

/**
 * Check if module is currently being loading
 */
bool jsrt_is_loading_commonjs(JSRT_ModuleLoader* loader, const char* resolved_path) {
  (void)loader;  // Currently using global stack, loader param for future use

  for (int i = 0; i < loading_stack.count; i++) {
    if (loading_stack.paths[i] && strcmp(loading_stack.paths[i], resolved_path) == 0) {
      return true;
    }
  }
  return false;
}

/**
 * Get the module object for a module that is currently being loaded (circular dependency)
 * Returns the module.exports of the in-progress module, or JS_UNDEFINED if not found
 */
static JSValue jsrt_get_loading_module_exports(JSContext* ctx, const char* resolved_path) {
  for (int i = 0; i < loading_stack.count; i++) {
    if (loading_stack.paths[i] && strcmp(loading_stack.paths[i], resolved_path) == 0) {
      if (!JS_IsUndefined(loading_stack.modules[i])) {
        // Return the current module.exports (may have been modified by module code)
        return JS_GetPropertyStr(ctx, loading_stack.modules[i], "exports");
      }
      break;
    }
  }
  return JS_UNDEFINED;
}

/**
 * Set the module object for the most recently pushed loading entry
 */
static void jsrt_set_loading_module_commonjs(JSContext* ctx, const char* resolved_path, JSValue module) {
  (void)ctx;
  for (int i = loading_stack.count - 1; i >= 0; i--) {
    if (loading_stack.paths[i] && strcmp(loading_stack.paths[i], resolved_path) == 0) {
      loading_stack.modules[i] = JS_DupValue(ctx, module);
      return;
    }
  }
}

/**
 * Push module to loading stack
 */
int jsrt_push_loading_commonjs(JSRT_ModuleLoader* loader, const char* resolved_path) {
  (void)loader;  // Currently using global stack

  if (loading_stack.count >= MAX_LOADING_DEPTH) {
    MODULE_DEBUG_ERROR("Module loading stack overflow (depth > %d)", MAX_LOADING_DEPTH);
    return -1;
  }

  loading_stack.paths[loading_stack.count] = strdup(resolved_path);
  if (!loading_stack.paths[loading_stack.count]) {
    return -1;
  }

  loading_stack.modules[loading_stack.count] = JS_UNDEFINED;
  loading_stack.count++;
  MODULE_DEBUG_LOADER("Pushed to loading stack: %s (depth: %d)", resolved_path, loading_stack.count);
  return 0;
}

/**
 * Pop module from loading stack
 */
int jsrt_pop_loading_commonjs(JSRT_ModuleLoader* loader) {
  (void)loader;  // Currently using global stack

  if (loading_stack.count <= 0) {
    MODULE_DEBUG_ERROR("Module loading stack underflow");
    return -1;
  }

  loading_stack.count--;
  if (loading_stack.paths[loading_stack.count]) {
    MODULE_DEBUG_LOADER("Popped from loading stack: %s (depth: %d)", loading_stack.paths[loading_stack.count],
                        loading_stack.count);
    free(loading_stack.paths[loading_stack.count]);
    loading_stack.paths[loading_stack.count] = NULL;
  }

  // Free the module reference if it was set
  // (normally freed by the caller before calling pop, but kept as safety net)
  if (!JS_IsNull(loading_stack.modules[loading_stack.count]) &&
      !JS_IsUndefined(loading_stack.modules[loading_stack.count])) {
    // Leak the reference - caller should have freed it with ctx before calling pop
    loading_stack.modules[loading_stack.count] = JS_UNDEFINED;
  }

  return 0;
}

/**
 * Get directory name from path (cross-platform)
 */
static char* get_dirname(const char* path) {
  if (!path) {
    return strdup(".");
  }

  // Find last path separator (/ or \)
  const char* last_sep = NULL;
  for (const char* p = path; *p; p++) {
    if (*p == '/' || *p == '\\') {
      last_sep = p;
    }
  }

  if (!last_sep) {
    return strdup(".");
  }

  size_t len = last_sep - path;
  if (len == 0) {
    return strdup("/");  // Root directory
  }

  char* dirname = malloc(len + 1);
  if (!dirname) {
    return NULL;
  }

  memcpy(dirname, path, len);
  dirname[len] = '\0';
  return dirname;
}

/**
 * Strip shebang line (#!/usr/bin/env node) from content if present.
 * Returns a pointer into the original content (past the first line),
 * or the original content if no shebang is present.
 * Updates *out_len to the remaining length.
 */
/**
 * Strip shebang line from source code.
 * Uses content_len instead of strlen to handle files containing NULL bytes.
 * (Some data files like pinyin dictionaries contain NULL bytes in comments,
 * which would cause strlen to return a truncated length.)
 */
static const char* strip_shebang(const char* content, size_t content_len, size_t* out_len) {
  if (content_len >= 2 && content[0] == '#' && content[1] == '!') {
    const char* nl = memchr(content, '\n', content_len);
    if (nl) {
      *out_len = content_len - (nl + 1 - content);
      return nl + 1;
    }
    *out_len = 0;
    return "";
  }
  *out_len = content_len;
  return content;
}

/**
 * Sanitize source code by replacing NULL bytes with spaces.
 *
 * NULL bytes in JavaScript source code are not valid characters. However, some
 * data files (e.g., pinyin dictionaries) may contain NULL bytes in comments
 * like slash-star NULL slash-star. These NULL bytes cause strlen() to return
 * a truncated length, which causes QuickJS to report "unexpected end of comment"
 * because it thinks the source code ends at the NULL byte.
 *
 * Replacing NULL bytes with spaces preserves the source code structure while
 * making strlen() work correctly.
 */
static void sanitize_null_bytes(char* content, size_t len) {
  for (size_t i = 0; i < len; i++) {
    if (content[i] == '\0') {
      content[i] = ' ';
    }
  }
}

/**
 * Create CommonJS wrapper code
 *
 * Uses content_len to handle files with NULL bytes correctly.
 * Sanitizes NULL bytes to spaces to ensure strlen() works on the result.
 */
char* create_wrapper_code(const char* content, const char* resolved_path) {
  return create_wrapper_code_len(content, strlen(content), resolved_path);
}

/**
 * Create CommonJS wrapper code with explicit content length.
 * This is the preferred function when the content length is known (e.g., from
 * file_result.size), as it correctly handles files containing NULL bytes.
 */
char* create_wrapper_code_len(const char* content, size_t content_len, const char* resolved_path) {
  (void)resolved_path;  // Not used in wrapper itself, only passed as argument

  // CommonJS wrapper format:
  // (function(exports, require, module, __filename, __dirname) {
  //   <module code>
  // })

  if (!content) {
    MODULE_DEBUG_LOADER("Error: content is NULL in create_wrapper_code");
    return NULL;
  }

  // Strip shebang line if present — QuickJS would otherwise fail with
  // "invalid first character of private name" on the # character.
  size_t stripped_len;
  const char* content_ptr = strip_shebang(content, content_len, &stripped_len);

  // Build wrapper manually (not with snprintf %s) to handle NULL bytes.
  // snprintf %s stops at NULL bytes, truncating the content.
  static const char wrapper_prefix[] =
      "(function(exports, require, module, __filename, __dirname) {\n"
      "globalThis.__jsrt_cjs_modules&&globalThis.__jsrt_cjs_modules.add(__filename);\n";
  static const char wrapper_suffix[] = "\n})";

  size_t prefix_len = sizeof(wrapper_prefix) - 1;
  size_t suffix_len = sizeof(wrapper_suffix) - 1;
  size_t wrapper_size = prefix_len + stripped_len + suffix_len + 1;  // +1 for null terminator

  char* wrapper = malloc(wrapper_size);
  if (!wrapper) {
    return NULL;
  }

  // Copy prefix
  memcpy(wrapper, wrapper_prefix, prefix_len);

  // Copy content, replacing NULL bytes with spaces
  for (size_t i = 0; i < stripped_len; i++) {
    wrapper[prefix_len + i] = (content_ptr[i] == '\0') ? ' ' : content_ptr[i];
  }

  // Copy suffix
  memcpy(wrapper + prefix_len + stripped_len, wrapper_suffix, suffix_len);

  // Null terminator
  wrapper[prefix_len + stripped_len + suffix_len] = '\0';

  return wrapper;
}

/**
 * Load CommonJS module
 */
JSValue jsrt_load_commonjs_module(JSContext* ctx, JSRT_ModuleLoader* loader, const char* resolved_path,
                                  const char* specifier) {
  if (!ctx || !loader || !resolved_path) {
    MODULE_DEBUG_ERROR("Invalid arguments to jsrt_load_commonjs_module");
    return JS_EXCEPTION;
  }

  MODULE_DEBUG_LOADER("=== Loading CommonJS module: %s ===", resolved_path);

  /*
   * Check cache first.
   *
   * The presence of the entry decides the hit, not the value: a module with
   * `module.exports = undefined` is cached with an undefined value, and
   * testing the value would make it look like a miss - so the module body
   * ran again on every require().
   */
  if (loader->enable_cache && loader->cache && jsrt_module_cache_has(loader->cache, resolved_path)) {
    JSValue cached = jsrt_module_cache_get(loader->cache, resolved_path);
    MODULE_DEBUG_LOADER("Cache HIT for CommonJS module: %s", resolved_path);
    return cached;
  }

  // Check for circular dependency - return current module.exports (Node.js behavior)
  if (jsrt_is_loading_commonjs(loader, resolved_path)) {
    MODULE_DEBUG_LOADER("Circular dependency detected, returning current module.exports: %s", resolved_path);

    // In Node.js, when a circular dependency is detected, require() returns the
    // current module.exports of the in-progress module. This may have been partially
    // populated (e.g., module.exports = SomeClass may have already executed).
    JSValue partial_exports = jsrt_get_loading_module_exports(ctx, resolved_path);
    if (!JS_IsUndefined(partial_exports)) {
      return partial_exports;
    }

    // Fallback: return a new empty exports object (should not normally happen)
    MODULE_DEBUG_LOADER("Circular dep: no module object found, returning empty exports");
    JSValue exports_obj = JS_NewObject(ctx);
    return exports_obj;
  }

  // Mark module as loading
  if (jsrt_push_loading_commonjs(loader, resolved_path) != 0) {
    return jsrt_module_throw_error(ctx, JSRT_MODULE_INTERNAL_ERROR, "Failed to track module loading state");
  }

  JSRT_Runtime* runtime = (JSRT_Runtime*)JS_GetContextOpaque(ctx);
  JSRT_CompileCacheConfig* compile_cache = runtime ? runtime->compile_cache : NULL;
  bool compile_cache_enabled = compile_cache && jsrt_compile_cache_is_enabled(compile_cache);
  JSValue compiled_bytecode = JS_UNDEFINED;
  bool bytecode_cache_hit = false;

  if (compile_cache_enabled) {
    compiled_bytecode = jsrt_compile_cache_lookup(ctx, compile_cache, resolved_path);
    if (!JS_IsUndefined(compiled_bytecode)) {
      bytecode_cache_hit = true;
      MODULE_DEBUG_LOADER("Compile cache HIT for CommonJS bytecode: %s", resolved_path);
    }
  }

  // Load module content via protocol dispatcher (with load hook support)
  JSRT_ReadFileResult file_result = {0};
  char* wrapper_code = NULL;
  // UMD global variable name detected from source (set only on a source load).
  char umd_varname[64] = {0};

  if (!bytecode_cache_hit) {
    // Load module content directly via protocol dispatcher.
    //
    // Note: We intentionally do NOT use load hooks for CommonJS modules.
    // Load hooks (registered via module.register()) are primarily for ESM
    // module customization (e.g., assets:// protocol handling, code injection).
    // For CJS modules, load hooks can cause issues because:
    // 1. Hook-provided strings are C strings (NULL-terminated), which truncates
    //    content at NULL bytes (e.g., pinyin dictionary files contain NULL bytes)
    // 2. CJS modules don't need assets:// protocol handling or initEnv injection
    // 3. Direct loading via protocol dispatcher correctly handles NULL bytes
    //    because it uses file_result.size (binary length) instead of strlen.
    file_result = jsrt_load_content_by_protocol(resolved_path);

    if (file_result.error != JSRT_READ_FILE_OK) {
      jsrt_pop_loading_commonjs(loader);
      {
        char buf[1024];
        snprintf(buf, sizeof(buf), "Cannot find module '%s'",
                 specifier ? specifier : resolved_path);
        return jsrt_module_throw_node_error(ctx, "MODULE_NOT_FOUND", buf);
      }
    }

    MODULE_DEBUG_LOADER("Loaded content for %s (%zu bytes)", resolved_path, file_result.size);

    // UMD global detection: scan the source we already read for `root.VARNAME =
    // factory()` patterns now (while the buffer is still alive), and remember
    // the variable name. Setting globalThis[VARNAME] happens after JS_Call below
    // once module.exports is final. This avoids re-opening/re-reading the whole
    // file a second time for every CommonJS module.
    if (file_result.size > 0 && file_result.size < 10 * 1024 * 1024) {
      char* src = file_result.data;
      size_t src_size = file_result.size;
      // Fast rejection: every UMD branch ends with `factory()`. If the source
      // doesn't contain that token at all, skip the 4 full-buffer pattern scans.
      // Vast majority of modules are not UMD, so this short-circuits them.
      char* root_patterns[] = {"root.", "globalThis.", "window.", "self."};
      for (int p = 0; p < 4 && !umd_varname[0]; p++) {
        size_t pat_len = strlen(root_patterns[p]);
        char* search_pos = src;
        while ((search_pos = strstr(search_pos, root_patterns[p])) != NULL) {
          char* ident_start = search_pos + pat_len;
          char* ident_end = ident_start;
          while (ident_end < src + src_size &&
                 (isalnum((unsigned char)*ident_end) || *ident_end == '_' || *ident_end == '$')) {
            ident_end++;
          }
          size_t var_len = ident_end - ident_start;
          if (var_len > 0 && var_len < sizeof(umd_varname) - 1) {
            char* after = ident_end;
            while (after < src + src_size && (*after == ' ' || *after == '\t')) after++;
            if (after < src + src_size && *after == '=') {
              after++;
              while (after < src + src_size && (*after == ' ' || *after == '\t')) after++;
              if (after + 9 <= src + src_size && strncmp(after, "factory()", 9) == 0) {
                memcpy(umd_varname, ident_start, var_len);
                umd_varname[var_len] = '\0';
                break;
              }
            }
          }
          search_pos += pat_len;
        }
      }
    }

    // Create wrapper code with explicit content length to handle NULL bytes correctly
    wrapper_code = jsrt_create_enhanced_wrapper_code_len(file_result.data, file_result.size, resolved_path);
    JSRT_ReadFileResultFree(&file_result);

    if (!wrapper_code) {
      jsrt_pop_loading_commonjs(loader);
      return jsrt_module_throw_error(ctx, JSRT_MODULE_INTERNAL_ERROR, "Failed to create wrapper code");
    }

    int eval_flags = JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY;
    compiled_bytecode = JS_Eval(ctx, wrapper_code, strlen(wrapper_code), resolved_path, eval_flags);
    free(wrapper_code);
    wrapper_code = NULL;

    if (JS_IsException(compiled_bytecode)) {
      jsrt_pop_loading_commonjs(loader);
      return JS_EXCEPTION;
    }

    if (compile_cache_enabled) {
      if (!jsrt_compile_cache_store(ctx, compile_cache, resolved_path, compiled_bytecode)) {
        MODULE_DEBUG_LOADER("Compile cache store failed for %s", resolved_path);
      }
    }
  }

  JSValue func = JS_EvalFunction(ctx, compiled_bytecode);
  compiled_bytecode = JS_UNDEFINED;

  if (JS_IsException(func)) {
    jsrt_pop_loading_commonjs(loader);
    return JS_EXCEPTION;
  }

  // Create module and exports objects
  JSValue module = JS_NewObject(ctx);
  if (JS_IsException(module)) {
    JS_FreeValue(ctx, func);
    jsrt_pop_loading_commonjs(loader);
    return JS_EXCEPTION;
  }

  JSValue exports = JS_NewObject(ctx);
  if (JS_IsException(exports)) {
    JS_FreeValue(ctx, func);
    JS_FreeValue(ctx, module);
    jsrt_pop_loading_commonjs(loader);
    return JS_EXCEPTION;
  }

  // Set module properties (check for exceptions)
  if (JS_SetPropertyStr(ctx, module, "exports", JS_DupValue(ctx, exports)) < 0 ||
      JS_SetPropertyStr(ctx, module, "id", JS_NewString(ctx, resolved_path)) < 0 ||
      JS_SetPropertyStr(ctx, module, "filename", JS_NewString(ctx, resolved_path)) < 0 ||
      JS_SetPropertyStr(ctx, module, "loaded", JS_NewBool(ctx, false)) < 0) {
    free(wrapper_code);
    JS_FreeValue(ctx, module);
    JS_FreeValue(ctx, exports);
    jsrt_pop_loading_commonjs(loader);
    return JS_EXCEPTION;
  }

  // Store the module object in the loading stack BEFORE calling the wrapper function.
  // This enables circular dependency support: when a circular require() is detected,
  // we return the current module.exports (which may have been partially populated).
  jsrt_set_loading_module_commonjs(ctx, resolved_path, module);

  // Compile wrapper function
  // Create require function for this module
  JSValue require_func = jsrt_create_require_function(ctx, loader, resolved_path);
  if (JS_IsException(require_func)) {
    JS_FreeValue(ctx, func);
    JS_FreeValue(ctx, module);
    JS_FreeValue(ctx, exports);
    // Free the DupValue'd module reference in the loading stack before popping
    // (jsrt_pop_loading_commonjs doesn't have ctx, so we free here)
    if (loading_stack.count > 0) {
      int idx = loading_stack.count - 1;
      if (!JS_IsNull(loading_stack.modules[idx]) && !JS_IsUndefined(loading_stack.modules[idx])) {
        JS_FreeValue(ctx, loading_stack.modules[idx]);
        loading_stack.modules[idx] = JS_UNDEFINED;
      }
    }
    jsrt_pop_loading_commonjs(loader);
    return JS_EXCEPTION;
  }

  // Calculate __dirname
  char* dirname = get_dirname(resolved_path);
  if (!dirname) {
    dirname = strdup(".");
  }

  // Call wrapper function with CommonJS environment
  JSValue args[5] = {
      JS_DupValue(ctx, exports),         // exports
      require_func,                      // require
      JS_DupValue(ctx, module),          // module
      JS_NewString(ctx, resolved_path),  // __filename
      JS_NewString(ctx, dirname)         // __dirname
  };

  free(dirname);

  // Node.js binds the CommonJS wrapper function's `this` to module.exports
  // (not globalThis). Use the initial exports object — the same object passed
  // as the first argument — so top-level `this.foo = 1` populates exports.
  JSValue this_val = JS_DupValue(ctx, exports);
  JSValue result = JS_Call(ctx, func, this_val, 5, args);
  JS_FreeValue(ctx, this_val);

  // Clean up arguments and function
  JS_FreeValue(ctx, func);
  for (int i = 0; i < 5; i++) {
    JS_FreeValue(ctx, args[i]);
  }

  // Free the module reference stored in the loading stack, then pop
  // (jsrt_pop_loading_commonjs doesn't have ctx, so we free here)
  if (loading_stack.count > 0) {
    int idx = loading_stack.count - 1;
    if (!JS_IsNull(loading_stack.modules[idx]) &&
        !JS_IsUndefined(loading_stack.modules[idx])) {
      JS_FreeValue(ctx, loading_stack.modules[idx]);
      loading_stack.modules[idx] = JS_UNDEFINED;
    }
  }

  // Mark module as no longer loading
  jsrt_pop_loading_commonjs(loader);

  if (JS_IsException(result)) {
    JS_FreeValue(ctx, module);
    JS_FreeValue(ctx, exports);
    return JS_EXCEPTION;
  }

  JS_FreeValue(ctx, result);

  // UMD global variable detection: set globalThis[VARNAME] = module.exports so
  // that ESM files using `import './umd-module.js'` (without binding) can reach
  // the global. The variable name was already scanned from the in-memory source
  // above (no second file read). On a bytecode-cache hit no source was loaded,
  // so fall back to reading the file once to preserve behavior.
  if (!umd_varname[0]) {
    FILE* fp = fopen(resolved_path, "rb");
    if (fp) {
      fseek(fp, 0, SEEK_END);
      long fsize = ftell(fp);
      fseek(fp, 0, SEEK_SET);
      if (fsize > 0 && fsize < 10 * 1024 * 1024) {
        char* src = malloc((size_t)fsize + 1);
        if (src) {
          size_t nread = fread(src, 1, (size_t)fsize, fp);
          src[nread] = '\0';
          char* root_patterns[] = {"root.", "globalThis.", "window.", "self."};
          for (int p = 0; p < 4 && !umd_varname[0]; p++) {
            size_t pat_len = strlen(root_patterns[p]);
            char* search_pos = src;
            while ((search_pos = strstr(search_pos, root_patterns[p])) != NULL) {
              char* ident_start = search_pos + pat_len;
              char* ident_end = ident_start;
              while (isalnum((unsigned char)*ident_end) || *ident_end == '_' || *ident_end == '$') ident_end++;
              size_t var_len = ident_end - ident_start;
              if (var_len > 0 && var_len < sizeof(umd_varname) - 1) {
                char* after = ident_end;
                while (*after == ' ' || *after == '\t') after++;
                if (*after == '=') {
                  after++;
                  while (*after == ' ' || *after == '\t') after++;
                  if (strncmp(after, "factory()", 9) == 0) {
                    memcpy(umd_varname, ident_start, var_len);
                    umd_varname[var_len] = '\0';
                    break;
                  }
                }
              }
              search_pos += pat_len;
            }
          }
          free(src);
        }
      }
      fclose(fp);
    }
  }
  if (umd_varname[0]) {
    JSValue mod_exports = JS_GetPropertyStr(ctx, module, "exports");
    if (JS_IsObject(mod_exports)) {
      JSValue global_obj = JS_GetGlobalObject(ctx);
      JSValue existing = JS_GetPropertyStr(ctx, global_obj, umd_varname);
      if (JS_IsUndefined(existing) || JS_IsNull(existing)) {
        MODULE_DEBUG_LOADER("UMD: setting globalThis.%s = module.exports for %s", umd_varname, resolved_path);
        JS_SetPropertyStr(ctx, global_obj, umd_varname, JS_DupValue(ctx, mod_exports));
      }
      JS_FreeValue(ctx, existing);
      JS_FreeValue(ctx, global_obj);
    }
    JS_FreeValue(ctx, mod_exports);
  }

  // Get final module.exports (may have been reassigned)
  JSValue module_exports = JS_GetPropertyStr(ctx, module, "exports");

  // Mark module as loaded
  JS_SetPropertyStr(ctx, module, "loaded", JS_NewBool(ctx, true));

  /*
   * Mirror the entry into require.cache so that the map Node exposes
   * reflects the modules that were actually loaded.
   *
   * Node's require.cache maps the resolved filename to the *module object*
   * (which carries .exports, .id, .filename, .loaded), not to the exports
   * value. Code such as fastify's getPluginName() reads `cache[key].exports`,
   * so storing the exports value there breaks it with
   * "cannot read property 'exports' of undefined".
   *
   * The module object is duplicated, so it stays alive after the local
   * reference below is released.
   */
  {
    JSValue cache_obj = jsrt_commonjs_require_cache(ctx, loader);
    if (!JS_IsException(cache_obj)) {
      /* JS_SetPropertyStr consumes the value, so a duplicate is passed. */
      JS_SetPropertyStr(ctx, cache_obj, resolved_path, JS_DupValue(ctx, module));
      JS_FreeValue(ctx, cache_obj);
    } else {
      JS_FreeValue(ctx, cache_obj);
    }
  }

  // Free temporary objects
  JS_FreeValue(ctx, module);
  JS_FreeValue(ctx, exports);

  // Cache the result
  if (loader->enable_cache && loader->cache) {
    jsrt_module_cache_put(loader->cache, resolved_path, module_exports);
  }

  MODULE_DEBUG_LOADER("Successfully loaded CommonJS module: %s", resolved_path);
  return module_exports;
}

/**
 * CommonJS require() implementation
 */
static JSValue js_commonjs_require(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int magic,
                                   JSValue* func_data) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "require() expects at least 1 argument");
  }

  const char* specifier = JS_ToCString(ctx, argv[0]);
  if (!specifier) {
    return JS_EXCEPTION;
  }

  MODULE_DEBUG_LOADER("js_commonjs_require called with specifier='%s'", specifier);

  // Get module path and loader from func_data
  if (!func_data) {
    MODULE_DEBUG_ERROR("func_data is NULL");
    JS_FreeCString(ctx, specifier);
    return JS_ThrowInternalError(ctx, "Invalid require() function data (NULL)");
  }

  if (JS_IsUndefined(func_data[0])) {
    MODULE_DEBUG_ERROR("func_data[0] is undefined");
    JS_FreeCString(ctx, specifier);
    return JS_ThrowInternalError(ctx, "Invalid require() function data (path undefined)");
  }

  if (JS_IsUndefined(func_data[1])) {
    MODULE_DEBUG_ERROR("func_data[1] is undefined");
    JS_FreeCString(ctx, specifier);
    return JS_ThrowInternalError(ctx, "Invalid require() function data (loader undefined)");
  }

  const char* module_path = JS_ToCString(ctx, func_data[0]);
  if (!module_path) {
    JS_FreeCString(ctx, specifier);
    return JS_EXCEPTION;
  }

  MODULE_DEBUG_LOADER("module_path='%s'", module_path);

  // Get loader pointer
  void* loader_ptr;
  int64_t loader_int64;
  if (JS_ToBigInt64(ctx, &loader_int64, func_data[1]) != 0) {
    MODULE_DEBUG_ERROR("Failed to convert func_data[1] to BigInt64");
    JS_FreeCString(ctx, specifier);
    JS_FreeCString(ctx, module_path);
    return JS_ThrowInternalError(ctx, "Invalid loader pointer (conversion failed)");
  }
  loader_ptr = (void*)(intptr_t)loader_int64;
  MODULE_DEBUG_LOADER("loader_ptr=%p", loader_ptr);

  JSRT_ModuleLoader* loader = (JSRT_ModuleLoader*)loader_ptr;

  MODULE_DEBUG_LOADER("require('%s') from module: %s", specifier, module_path);

#ifdef JSRT_NODE_COMPAT
  // Compact Node mode: check bare name as node module for CommonJS
  // Import path utility functions
  extern bool is_absolute_path(const char* path);
  extern bool is_relative_path(const char* path);
  extern bool JSRT_IsNodeModule(const char* name);

  // Get runtime to check compact_node_mode
  JSRT_Runtime* rt = (JSRT_Runtime*)JS_GetContextOpaque(ctx);
  if (rt && rt->compact_node_mode && !is_absolute_path(specifier) && !is_relative_path(specifier) &&
      JSRT_IsNodeModule(specifier)) {
    MODULE_DEBUG_LOADER("Compact Node mode (CJS): resolving '%s' as 'node:%s'", specifier, specifier);

    // Load as node: module
    char* node_specifier = malloc(strlen(specifier) + 6);
    if (node_specifier) {
      sprintf(node_specifier, "node:%s", specifier);

      JSRT_ModuleRequestType previous_request_type = loader->current_request_type;
      loader->current_request_type = JSRT_MODULE_REQUEST_COMMONJS;
      JSValue result = jsrt_load_module(loader, node_specifier, module_path);
      loader->current_request_type = previous_request_type;

      free(node_specifier);
      JS_FreeCString(ctx, specifier);
      JS_FreeCString(ctx, module_path);
      return result;
    }
  }
#endif

  JSRT_ModuleRequestType previous_request_type = loader->current_request_type;
  loader->current_request_type = JSRT_MODULE_REQUEST_COMMONJS;

  // Load the module (this will handle resolution, detection, and loading)
  JSValue result = jsrt_load_module(loader, specifier, module_path);

  loader->current_request_type = previous_request_type;

  JS_FreeCString(ctx, specifier);
  JS_FreeCString(ctx, module_path);

  return result;
}

/**
 * require.resolve(request, [options]) - Resolve module path without loading it
 * Compatible with Node.js require.resolve behavior
 */
static JSValue js_commonjs_require_resolve(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv,
                                          int magic, JSValue* func_data) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "require.resolve() requires at least one argument");
  }

  /*
   * The module path of the caller (func_data[0]).
   *
   * Relative specifiers must be resolved against the *calling module's*
   * directory, not against the current working directory. Without it,
   * require.resolve('./dep.js') inside a module in a subdirectory returned
   * the unresolved relative string "./dep.js" instead of an absolute path.
   */
  const char* caller_path = NULL;
  if (func_data && !JS_IsUndefined(func_data[0]) && !JS_IsException(func_data[0]) &&
      JS_IsString(func_data[0])) {
    caller_path = JS_ToCString(ctx, func_data[0]);
  }

  const char* request = JS_ToCString(ctx, argv[0]);
  if (!request) {
    return JS_EXCEPTION;
  }

  // Check if it's a builtin module (return as-is, like Module._resolveFilename)
  if (JSRT_IsNodeModule(request)) {
    JSValue result = JS_NewString(ctx, request);
    JS_FreeCString(ctx, request);
    return result;
  }

  // Handle node: prefixed builtins
  if (strncmp(request, "node:", 5) == 0) {
    const char* name = request + 5;
    if (JSRT_IsNodeModule(name)) {
      JSValue result = JS_NewString(ctx, request);
      JS_FreeCString(ctx, request);
      return result;
    }
  }

  // Get runtime and module loader from context
  JSRT_Runtime* rt = JS_GetContextOpaque(ctx);
  if (!rt || !rt->module_loader) {
    JS_FreeCString(ctx, request);
    return JS_ThrowInternalError(ctx, "require.resolve: module loader not available");
  }

  /*
   * Resolve the specifier.
   *
   * options.paths (require.resolve(request, { paths: [...] })) provides
   * additional directories to search; Node tries them in order, before the
   * normal resolution.
   */
  JSRT_ResolvedPath* resolved = NULL;

  if (argc > 1 && JS_IsObject(argv[1])) {
    JSValue paths = JS_GetPropertyStr(ctx, argv[1], "paths");
    if (!JS_IsException(paths) && JS_IsArray(ctx, paths)) {
      uint32_t len = 0;
      JSValue len_val = JS_GetPropertyStr(ctx, paths, "length");
      JS_ToUint32(ctx, &len, len_val);
      JS_FreeValue(ctx, len_val);
      for (uint32_t i = 0; i < len && !resolved; i++) {
        JSValue dir = JS_GetPropertyUint32(ctx, paths, i);
        const char* dir_str = JS_ToCString(ctx, dir);
        if (dir_str) {
          /* jsrt_resolve_path expects the base to be a directory. */
          JSRT_ResolvedPath* r = jsrt_resolve_path(ctx, request, dir_str, false);
          if (r) {
            resolved = r;
          }
          JS_FreeCString(ctx, dir_str);
        }
        JS_FreeValue(ctx, dir);
      }
    }
    JS_FreeValue(ctx, paths);
  }

  if (!resolved) {
    resolved = jsrt_resolve_path(ctx, request, caller_path, false);
  }

  if (caller_path) {
    JS_FreeCString(ctx, caller_path);
  }

  /*
   * The resolver only computes a candidate path; it does not check that the
   * file exists. Node's require.resolve() throws MODULE_NOT_FOUND for a
   * missing module, so the existence is verified here.
   */
  if (resolved) {
    bool exists = false;
    if (resolved->resolved_path) {
      FILE* f = fopen(resolved->resolved_path, "rb");
      if (f) {
        exists = true;
        fclose(f);
      }
    }
    if (!exists) {
      jsrt_resolved_path_free(resolved);
      resolved = NULL;
    }
  }

  if (!resolved) {
    /* Node throws MODULE_NOT_FOUND here; the previous code returned the
     * unresolved request string instead. */
    char buf[1024];
    snprintf(buf, sizeof(buf), "Cannot find module '%s'", request);
    JS_FreeCString(ctx, request);
    return jsrt_module_throw_node_error(ctx, "MODULE_NOT_FOUND", buf);
  }

  // Return resolved path
  JSValue result = JS_NewString(ctx, resolved->resolved_path);
  jsrt_resolved_path_free(resolved);
  JS_FreeCString(ctx, request);

  return result;
}

/**
 * Create require() function bound to module path
 */
/*
 * The shared require.cache object for this loader.
 *
 * Created on first use and kept on the loader, so every require function of
 * the runtime sees the same map.
 */
JSValue jsrt_commonjs_require_cache(JSContext* ctx, JSRT_ModuleLoader* loader) {
  if (!ctx || !loader) {
    return JS_EXCEPTION;
  }
  if (JS_IsUndefined(loader->require_cache_obj)) {
    JSValue obj = JS_NewObject(ctx);
    if (JS_IsException(obj)) {
      return obj;
    }
    loader->require_cache_obj = obj;
  }
  return JS_DupValue(ctx, loader->require_cache_obj);
}

JSValue jsrt_create_require_function(JSContext* ctx, JSRT_ModuleLoader* loader, const char* module_path) {
  if (!ctx || !loader || !module_path) {
    return JS_EXCEPTION;
  }

  // Create function data array [module_path, loader_ptr]
  JSValue func_data[2];
  func_data[0] = JS_NewString(ctx, module_path);
  func_data[1] = JS_NewBigInt64(ctx, (int64_t)(intptr_t)loader);

  if (JS_IsException(func_data[0]) || JS_IsException(func_data[1])) {
    JS_FreeValue(ctx, func_data[0]);
    JS_FreeValue(ctx, func_data[1]);
    return JS_EXCEPTION;
  }

  // Create function with data
  JSValue require_func = JS_NewCFunctionData(ctx, js_commonjs_require, 1, 0, 2, func_data);

  if (JS_IsException(require_func)) {
    JS_FreeValue(ctx, func_data[0]);
    JS_FreeValue(ctx, func_data[1]);
    return JS_EXCEPTION;
  }

  /* [leak-fix] JS_NewCFunctionData 内部对每个 data[i] 做了 JS_DupValue，
   * 函数对象持有自己的引用；调用者创建的这两份引用必须在这里释放，
   * 否则 module_path 字符串 ref 永远不归零（LSan 每次运行固定泄露 77B）。 */
  JS_FreeValue(ctx, func_data[0]);
  JS_FreeValue(ctx, func_data[1]);

  // Add require.resolve, require.cache, require.extensions, require.main properties
  // These are expected to be present on require functions in Node.js

  // Create a resolve function that calls Module._resolveFilename when available
  // We use a bound function to ensure we can access the Module constructor when needed
  /*
   * require.resolve is created with the caller's module path as function
   * data, so relative specifiers resolve against the calling module.
   */
  {
    JSValue resolve_data[1];
    resolve_data[0] = JS_NewString(ctx, module_path);
    JSValue resolve_func = JS_NewCFunctionData(ctx, js_commonjs_require_resolve, 1, 0, 1, resolve_data);
    JS_FreeValue(ctx, resolve_data[0]);
    if (!JS_IsException(resolve_func)) {
      JS_SetPropertyStr(ctx, require_func, "resolve", resolve_func);
    } else {
      JS_FreeValue(ctx, resolve_func);
    }
  }

  /*
   * require.cache
   *
   * Node exposes the loaded-module map on every require function, and all
   * of them share the same object. It used to be a fresh empty object per
   * require function, so it never reflected anything.
   *
   * The object is stored on the loader (one per runtime) and the same
   * reference is handed to every require function.
   */
  JSValue cache_obj = jsrt_commonjs_require_cache(ctx, loader);
  if (!JS_IsException(cache_obj)) {
    JS_SetPropertyStr(ctx, require_func, "cache", cache_obj);
  } else {
    JS_FreeValue(ctx, cache_obj);
  }

  JSValue extensions_obj = JS_NewObject(ctx);
  if (!JS_IsException(extensions_obj)) {
    JS_SetPropertyStr(ctx, require_func, "extensions", extensions_obj);
  } else {
    JS_FreeValue(ctx, extensions_obj);
  }

  // require.main - undefined for now (set when main module runs)
  JS_SetPropertyStr(ctx, require_func, "main", JS_UNDEFINED);

  // func_data values are now owned by the function
  // Don't free them here

  return require_func;
}
