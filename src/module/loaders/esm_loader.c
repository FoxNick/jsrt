/**
 * ES Module Loader Implementation
 */

#include "esm_loader.h"
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../node/module/compile_cache.h"
#include "../../node/module/hooks.h"
#include "../../runtime.h"  // For JSRT_Runtime
#include "../core/module_cache.h"
#include "../protocols/protocol_dispatcher.h"
#include "../resolver/path_resolver.h"
#include "../detector/format_detector.h"
#include "../util/module_debug.h"
#include "../util/module_errors.h"

/*
 * Per-loader cache of already-evaluated ES modules.
 *
 * Without it every require()/import of the same file re-compiled and
 * re-evaluated the module: the module body ran again on each load, and two
 * loads of the same file produced two different namespaces (so live bindings
 * were broken as well).
 *
 * Keyed by the resolved absolute path. The JSModuleDef* is owned by
 * QuickJS's module table and stays valid for the runtime's lifetime.
 */
typedef struct JSRT_EsmModuleEntry {
  char* path;
  JSModuleDef* module;
  /* The CommonJS-interop wrapper handed to require() callers. Kept so that
   * two requires of the same file return the very same object. */
  JSValue wrapper;
  struct JSRT_EsmModuleEntry* next;
} JSRT_EsmModuleEntry;

static JSRT_EsmModuleEntry* jsrt_esm_modules = NULL;

static JSRT_EsmModuleEntry* jsrt_esm_module_find(const char* path) {
  for (JSRT_EsmModuleEntry* e = jsrt_esm_modules; e; e = e->next) {
    if (strcmp(e->path, path) == 0) {
      return e;
    }
  }
  return NULL;
}

static JSModuleDef* jsrt_esm_module_lookup(const char* path) {
  JSRT_EsmModuleEntry* e = jsrt_esm_module_find(path);
  return e ? e->module : NULL;
}

static void jsrt_esm_module_store(const char* path, JSModuleDef* module) {
  if (jsrt_esm_module_find(path)) {
    return;
  }
  JSRT_EsmModuleEntry* e = (JSRT_EsmModuleEntry*)malloc(sizeof(JSRT_EsmModuleEntry));
  if (!e) {
    return;
  }
  e->path = strdup(path);
  if (!e->path) {
    free(e);
    return;
  }
  e->module = module;
  e->wrapper = JS_UNDEFINED;
  e->next = jsrt_esm_modules;
  jsrt_esm_modules = e;
}

#ifdef _WIN32
#include <direct.h>  // For _getcwd
#include <windows.h>
#define getcwd _getcwd
#define PATH_SEP '\\'
#else
#include <unistd.h>  // For getcwd
#define PATH_SEP '/'
#endif

/**
 * Convert file path to file:// URL
 */
char* jsrt_path_to_file_url(const char* path) {
  if (!path) {
    return NULL;
  }

  // Check if already a URL
  if (strstr(path, "://")) {
    return strdup(path);
  }

  size_t path_len = strlen(path);
  size_t url_len = path_len + 16;  // "file://" + path + extra for encoding
  char* url = malloc(url_len);
  if (!url) {
    return NULL;
  }

#ifdef _WIN32
  // Windows: Convert C:\path\to\file to file:///C:/path/to/file
  if (path_len >= 2 && isalpha(path[0]) && path[1] == ':') {
    // Drive letter path
    snprintf(url, url_len, "file:///%c:", toupper(path[0]));
    size_t offset = strlen(url);

    // Convert backslashes to forward slashes
    for (size_t i = 2; i < path_len && offset < url_len - 1; i++) {
      url[offset++] = (path[i] == '\\') ? '/' : path[i];
    }
    url[offset] = '\0';
  } else {
    // UNC path or relative path
    snprintf(url, url_len, "file://%s", path);
  }
#else
  // Unix: /path/to/file -> file:///path/to/file
  if (path[0] == '/') {
    snprintf(url, url_len, "file://%s", path);
  } else {
    snprintf(url, url_len, "file:///%s", path);
  }
#endif

  return url;
}

/**
 * import.meta.resolve() implementation
 */
static JSValue js_import_meta_resolve(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int magic,
                                      JSValue* func_data) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "import.meta.resolve() expects at least 1 argument");
  }

  const char* specifier = JS_ToCString(ctx, argv[0]);
  if (!specifier) {
    return JS_EXCEPTION;
  }

  // Get module path and loader from func_data
  if (!func_data || JS_IsUndefined(func_data[0]) || JS_IsUndefined(func_data[1])) {
    JS_FreeCString(ctx, specifier);
    return JS_ThrowInternalError(ctx, "Invalid import.meta.resolve() function data");
  }

  const char* module_path = JS_ToCString(ctx, func_data[0]);
  if (!module_path) {
    JS_FreeCString(ctx, specifier);
    return JS_EXCEPTION;
  }

  // Get loader pointer
  void* loader_ptr;
  int64_t loader_int64;
  if (JS_ToBigInt64(ctx, &loader_int64, func_data[1]) != 0) {
    JS_FreeCString(ctx, specifier);
    JS_FreeCString(ctx, module_path);
    return JS_ThrowInternalError(ctx, "Invalid loader pointer");
  }
  loader_ptr = (void*)(intptr_t)loader_int64;

  JSRT_ModuleLoader* loader = (JSRT_ModuleLoader*)loader_ptr;
  (void)loader;  // Use loader if needed

  MODULE_DEBUG_LOADER("import.meta.resolve('%s') from: %s", specifier, module_path);

  // Resolve the specifier using path resolver
  JSRT_ResolvedPath* resolved = jsrt_resolve_path(ctx, specifier, module_path, true);

  JS_FreeCString(ctx, specifier);
  JS_FreeCString(ctx, module_path);

  if (!resolved) {
    return JS_ThrowReferenceError(ctx, "Cannot resolve specifier");
  }

  // Convert to URL
  char* url = jsrt_path_to_file_url(resolved->resolved_path);
  jsrt_resolved_path_free(resolved);

  if (!url) {
    return JS_ThrowInternalError(ctx, "Failed to convert path to URL");
  }

  JSValue result = JS_NewString(ctx, url);
  free(url);

  return result;
}

/**
 * Create import.meta.resolve() function
 */
JSValue jsrt_create_import_meta_resolve(JSContext* ctx, JSRT_ModuleLoader* loader, const char* module_path) {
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

  // Create function with data.
  // JS_NewCFunctionData duplicates every data[i], so the caller's
  // references have to be released afterwards.
  JSValue resolve_func = JS_NewCFunctionData(ctx, js_import_meta_resolve, 1, 0, 2, func_data);
  JS_FreeValue(ctx, func_data[0]);
  JS_FreeValue(ctx, func_data[1]);

  return resolve_func;
}

/**
 * Set up import.meta for module
 */
int jsrt_setup_import_meta(JSContext* ctx, JSModuleDef* module, JSRT_ModuleLoader* loader, const char* resolved_path) {
  if (!ctx || !module || !loader || !resolved_path) {
    return -1;
  }

  MODULE_DEBUG_LOADER("Setting up import.meta for: %s", resolved_path);

  // Get import.meta object
  JSValue meta_obj = JS_GetImportMeta(ctx, module);
  if (JS_IsUndefined(meta_obj)) {
    MODULE_DEBUG_ERROR("Failed to get import.meta object");
    return -1;
  }

  // Set import.meta.url
  char* url = jsrt_path_to_file_url(resolved_path);
  if (!url) {
    JS_FreeValue(ctx, meta_obj);
    return -1;
  }

  JS_SetPropertyStr(ctx, meta_obj, "url", JS_NewString(ctx, url));
  free(url);

  /*
   * import.meta.resolve(specifier)
   *
   * The function was implemented but never installed (it was commented out
   * "to avoid potential issues with function data conversion"), so
   * import.meta.resolve was undefined in every ES module.
   */
  {
    JSValue resolve_func = jsrt_create_import_meta_resolve(ctx, loader, resolved_path);
    if (JS_IsException(resolve_func)) {
      JS_FreeValue(ctx, meta_obj);
      return -1;
    }
    JS_SetPropertyStr(ctx, meta_obj, "resolve", resolve_func);
  }

  JS_FreeValue(ctx, meta_obj);

  MODULE_DEBUG_LOADER("import.meta setup complete for: %s", resolved_path);
  return 0;
}

/* ---- CJS named export scanner ---- */

typedef struct {
  char** items;
  int count;
  int capacity;
} ExportNameList;

static void export_list_init(ExportNameList* list) {
  list->items = NULL;
  list->count = 0;
  list->capacity = 0;
}

static bool export_list_contains(ExportNameList* list, const char* name, size_t name_len) {
  for (int i = 0; i < list->count; i++) {
    if (strlen(list->items[i]) == name_len && strncmp(list->items[i], name, name_len) == 0)
      return true;
  }
  return false;
}

static void export_list_add(ExportNameList* list, const char* name, size_t name_len) {
  if (name_len == 0 || export_list_contains(list, name, name_len))
    return;
  char* copy = malloc(name_len + 1);
  if (!copy) return;
  memcpy(copy, name, name_len);
  copy[name_len] = '\0';
  if (strcmp(copy, "default") == 0 || strcmp(copy, "__esModule") == 0 || strcmp(copy, "undefined") == 0) {
    free(copy);
    return;
  }
  if (list->count >= list->capacity) {
    list->capacity = list->capacity ? list->capacity * 2 : 8;
    list->items = realloc(list->items, list->capacity * sizeof(char*));
  }
  list->items[list->count++] = copy;
}

static void export_list_free(ExportNameList* list) {
  for (int i = 0; i < list->count; i++) free(list->items[i]);
  free(list->items);
  list->items = NULL;
  list->count = list->capacity = 0;
}

static bool is_ident_char(char c) {
  return isalnum((unsigned char)c) || c == '_' || c == '$';
}

/* Get parent directory of a file path */
static char* get_module_dir(const char* path) {
  if (!path) return NULL;
  /* Windows paths use '\\'; find the last of either separator. */
  const char* last_slash = strrchr(path, '/');
  const char* last_backslash = strrchr(path, '\\');
  const char* last_sep = last_slash;
  if (last_backslash && (!last_sep || last_backslash > last_sep)) last_sep = last_backslash;
  if (!last_sep) return strdup(".");
  size_t len = last_sep - path;
  if (len == 0) return strdup("/");
  char* dir = malloc(len + 1);
  if (dir) { memcpy(dir, path, len); dir[len] = '\0'; }
  return dir;
}

/* Read file contents into a malloc'd buffer; returns NULL if file not found */
static char* read_file_contents(const char* path, size_t* out_len) {
  FILE* f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  long fsize = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (fsize < 0) { fclose(f); return NULL; }
  char* buf = malloc(fsize + 1);
  if (!buf) { fclose(f); return NULL; }
  size_t bytes = fread(buf, 1, fsize, f);
  fclose(f);
  buf[bytes] = '\0';
  if (out_len) *out_len = bytes;
  return buf;
}

/* Resolve a relative require path against module_dir; tries .js and /index.js */
static char* resolve_relative_require(const char* module_dir, const char* req_path) {
  if (!module_dir || !req_path) return NULL;
  size_t dir_len = strlen(module_dir);
  size_t req_len = strlen(req_path);

  /* Build base path: module_dir + "/" + req_path */
  char* base = malloc(dir_len + 1 + req_len + 1);
  if (!base) return NULL;
  snprintf(base, dir_len + 1 + req_len + 1, "%s/%s", module_dir, req_path);

  /* Try as-is */
  FILE* f = fopen(base, "rb");
  if (f) { fclose(f); return base; }

  /* Try with .js extension */
  char* with_ext = malloc(strlen(base) + 8);
  if (with_ext) {
    snprintf(with_ext, strlen(base) + 8, "%s.js", base);
    f = fopen(with_ext, "rb");
    if (f) { fclose(f); free(base); return with_ext; }
    free(with_ext);
  }

  /* Try /index.js */
  char* index_path = malloc(strlen(base) + 12);
  if (index_path) {
    snprintf(index_path, strlen(base) + 12, "%s/index.js", base);
    f = fopen(index_path, "rb");
    if (f) { fclose(f); free(base); return index_path; }
    free(index_path);
  }

  free(base);
  return NULL;
}

/* Forward declaration for recursive scanning */
static char* scan_cjs_named_exports(const char* source, size_t length, const char* module_dir, int depth);

/* Parse comma-separated export names and add them to the list */
static void merge_export_names(ExportNameList* list, const char* names_str) {
  if (!names_str) return;
  const char* p = names_str;
  while (*p) {
    /* Skip whitespace and commas */
    while (*p == ',' || *p == ' ' || *p == '\t') p++;
    if (!*p) break;
    const char* start = p;
    while (*p && *p != ',' && *p != ' ' && *p != '\t') p++;
    export_list_add(list, start, p - start);
  }
}

/**
 * Scan CJS source for named exports.
 * Patterns: exports.NAME=, module.exports.NAME=, Object.defineProperty(exports,"NAME"),
 *           module.exports = require("...") (recursive)
 */
static char* scan_cjs_named_exports(const char* source, size_t length, const char* module_dir, int depth) {
  if (!source || length == 0) return NULL;

  ExportNameList list;
  export_list_init(&list);

  size_t pos = 0;
  while (pos < length) {
    char c = source[pos];

    /* Skip string literals */
    if (c == '"' || c == '\'' || c == '`') {
      char quote = c;
      pos++;
      while (pos < length) {
        if (source[pos] == '\\') { pos += 2; continue; }
        if (source[pos] == quote) { pos++; break; }
        if (quote == '`' && source[pos] == '$' && pos + 1 < length && source[pos+1] == '{') {
          pos += 2;
          int depth2 = 1;
          while (pos < length && depth2 > 0) {
            if (source[pos] == '{') depth2++;
            else if (source[pos] == '}') depth2--;
            else if (source[pos] == '"' || source[pos] == '\'' || source[pos] == '`') {
              char q2 = source[pos]; pos++;
              while (pos < length) {
                if (source[pos] == '\\') { pos += 2; continue; }
                if (source[pos] == q2) { pos++; break; }
                pos++;
              }
              continue;
            }
            pos++;
          }
          continue;
        }
        pos++;
      }
      continue;
    }

    /* Skip line comments */
    if (c == '/' && pos + 1 < length && source[pos+1] == '/') {
      while (pos < length && source[pos] != '\n') pos++;
      continue;
    }

    /* Skip block comments */
    if (c == '/' && pos + 1 < length && source[pos+1] == '*') {
      pos += 2;
      while (pos < length) {
        if (source[pos] == '*' && pos + 1 < length && source[pos+1] == '/') { pos += 2; break; }
        pos++;
      }
      continue;
    }

    /* Look for "exports." pattern */
    if (pos + 8 <= length && strncmp(&source[pos], "exports.", 8) == 0) {
      if (pos > 0 && is_ident_char(source[pos-1])) { pos++; continue; }
      size_t name_start = pos + 8;
      size_t name_end = name_start;
      while (name_end < length && is_ident_char(source[name_end])) name_end++;
      size_t check = name_end;
      while (check < length && isspace((unsigned char)source[check])) check++;
      if (check < length && source[check] == '=' && (check + 1 >= length || source[check+1] != '=')) {
        export_list_add(&list, &source[name_start], name_end - name_start);
      }
      pos = name_end;
      continue;
    }

    /* Look for "module.exports." pattern (named property assignment) */
    if (pos + 15 <= length && strncmp(&source[pos], "module.exports.", 15) == 0) {
      if (pos > 0 && is_ident_char(source[pos-1])) { pos++; continue; }
      size_t name_start = pos + 15;
      size_t name_end = name_start;
      while (name_end < length && is_ident_char(source[name_end])) name_end++;
      size_t check = name_end;
      while (check < length && isspace((unsigned char)source[check])) check++;
      if (check < length && source[check] == '=' && (check + 1 >= length || source[check+1] != '=')) {
        export_list_add(&list, &source[name_start], name_end - name_start);
      }
      pos = name_end;
      continue;
    }

    /* Look for "module.exports = require(" pattern (re-export) */
    if (pos + 14 <= length && strncmp(&source[pos], "module.exports", 14) == 0) {
      /* Check it's "module.exports =" not "module.exports.NAME" */
      size_t after = pos + 14;
      while (after < length && isspace((unsigned char)source[after])) after++;
      if (after < length && source[after] == '=' && (after + 1 >= length || source[after+1] != '=')) {
        /* It's "module.exports = ..." - check if followed by require("...") */
        size_t req_pos = after + 1;
        while (req_pos < length && isspace((unsigned char)source[req_pos])) req_pos++;
        if (req_pos + 7 <= length && strncmp(&source[req_pos], "require(", 8) == 0 && depth < 3 && module_dir) {
          size_t str_pos = req_pos + 8;
          while (str_pos < length && isspace((unsigned char)source[str_pos])) str_pos++;
          if (str_pos < length && (source[str_pos] == '"' || source[str_pos] == '\'')) {
            char quote = source[str_pos];
            str_pos++;
            size_t req_start = str_pos;
            while (str_pos < length && source[str_pos] != quote) str_pos++;
            size_t req_len = str_pos - req_start;
            if (req_len > 0) {
              char* req_path = malloc(req_len + 1);
              memcpy(req_path, &source[req_start], req_len);
              req_path[req_len] = '\0';
              /* Only resolve relative paths */
              if (req_path[0] == '.') {
                char* target = resolve_relative_require(module_dir, req_path);
                if (target) {
                  size_t target_len = 0;
                  char* target_src = read_file_contents(target, &target_len);
                  if (target_src) {
                    char* target_dir = get_module_dir(target);
                    char* sub_exports = scan_cjs_named_exports(target_src, target_len, target_dir, depth + 1);
                    if (sub_exports) {
                      merge_export_names(&list, sub_exports);
                      free(sub_exports);
                    }
                    free(target_dir);
                    free(target_src);
                  }
                  free(target);
                }
              }
              free(req_path);
            }
          }
        }
        pos = after + 1;
        continue;
      }
    }

    /* Look for Object.defineProperty(exports, "NAME" */
    if (pos + 30 <= length && strncmp(&source[pos], "Object.defineProperty(exports,", 30) == 0) {
      size_t str_pos = pos + 30;
      while (str_pos < length && isspace((unsigned char)source[str_pos])) str_pos++;
      if (str_pos < length && (source[str_pos] == '"' || source[str_pos] == '\'')) {
        char quote = source[str_pos];
        str_pos++;
        size_t name_start = str_pos;
        while (str_pos < length && source[str_pos] != quote) str_pos++;
        export_list_add(&list, &source[name_start], str_pos - name_start);
      }
      pos = str_pos + 1;
      continue;
    }

    /* Look for __exportStar(require("..."), exports) - TypeScript re-export pattern */
    if (pos + 21 <= length && strncmp(&source[pos], "__exportStar(require(", 21) == 0 && depth < 3 && module_dir) {
      size_t str_pos = pos + 21;
      while (str_pos < length && isspace((unsigned char)source[str_pos])) str_pos++;
      if (str_pos < length && (source[str_pos] == '"' || source[str_pos] == '\'')) {
        char quote = source[str_pos];
        str_pos++;
        size_t req_start = str_pos;
        while (str_pos < length && source[str_pos] != quote) str_pos++;
        size_t req_len = str_pos - req_start;
        if (req_len > 0) {
          char* req_path = malloc(req_len + 1);
          memcpy(req_path, &source[req_start], req_len);
          req_path[req_len] = '\0';
          if (req_path[0] == '.') {
            char* target = resolve_relative_require(module_dir, req_path);
            if (target) {
              size_t target_len = 0;
              char* target_src = read_file_contents(target, &target_len);
              if (target_src) {
                char* target_dir = get_module_dir(target);
                char* sub_exports = scan_cjs_named_exports(target_src, target_len, target_dir, depth + 1);
                if (sub_exports) {
                  merge_export_names(&list, sub_exports);
                  free(sub_exports);
                }
                free(target_dir);
                free(target_src);
              }
              free(target);
            }
          }
          free(req_path);
        }
      }
      pos = str_pos + 1;
      continue;
    }

    pos++;
  }

  /* Build comma-separated result string */
  if (list.count == 0) {
    export_list_free(&list);
    return NULL;
  }

  size_t total_len = 0;
  for (int i = 0; i < list.count; i++)
    total_len += strlen(list.items[i]) + 2;

  char* result = malloc(total_len + 1);
  if (!result) {
    export_list_free(&list);
    return NULL;
  }
  char* p = result;
  for (int i = 0; i < list.count; i++) {
    if (i > 0) { *p++ = ','; *p++ = ' '; }
    strcpy(p, list.items[i]);
    p += strlen(list.items[i]);
  }
  *p = '\0';
  export_list_free(&list);
  return result;
}

/**
 * Load ES module
 */
JSModuleDef* jsrt_load_esm_module(JSContext* ctx, JSRT_ModuleLoader* loader, const char* resolved_path,
                                  const char* specifier, bool evaluate) {
  if (!ctx || !loader || !resolved_path) {
    MODULE_DEBUG_ERROR("Invalid arguments to jsrt_load_esm_module");
    return NULL;
  }

  MODULE_DEBUG_LOADER("=== Loading ES module: %s ===", resolved_path);

  /*
   * Already evaluated? Return the cached module definition so the file is
   * not compiled and evaluated a second time.
   */
  {
    JSModuleDef* cached = jsrt_esm_module_lookup(resolved_path);
    if (cached) {
      MODULE_DEBUG_LOADER("ES module cache HIT: %s", resolved_path);
      return cached;
    }
  }

  // Check compile cache before loading content
  JSRT_Runtime* runtime = (JSRT_Runtime*)JS_GetContextOpaque(ctx);
  JSRT_CompileCacheConfig* compile_cache = runtime ? runtime->compile_cache : NULL;
  bool compile_cache_enabled = compile_cache && jsrt_compile_cache_is_enabled(compile_cache);
  JSValue compiled_bytecode = JS_UNDEFINED;
  bool bytecode_cache_hit = false;

  if (compile_cache_enabled) {
    compiled_bytecode = jsrt_compile_cache_lookup(ctx, compile_cache, resolved_path);
    if (!JS_IsUndefined(compiled_bytecode)) {
      bytecode_cache_hit = true;
      MODULE_DEBUG_LOADER("Compile cache HIT for ES module bytecode: %s", resolved_path);
    }
  }

  // Load module content via protocol dispatcher (only if cache miss)
  JSRT_ReadFileResult file_result = {0};

  if (!bytecode_cache_hit) {
    // Check for load hooks first (Node.js standard ESM customization hooks)
    // Load hooks can modify or replace module content before it's parsed
    bool content_loaded_by_hook = false;
    if (runtime && runtime->hook_registry && jsrt_hook_get_count(runtime->hook_registry) > 0) {
      MODULE_DEBUG_LOADER("Checking load hooks for: %s", resolved_path);

      // Build hook context
      JSRTHookContext hook_context = {0};
      hook_context.specifier = specifier ? specifier : resolved_path;
      hook_context.base_path = NULL;
      hook_context.resolved_url = resolved_path;
      hook_context.is_main_module = false;
      hook_context.condition_count = 0;
      hook_context.user_data = NULL;

      char* conditions[] = {"node", "default", NULL};

      // Execute load hooks
      JSRTHookLoadResult* hook_load_result =
          jsrt_hook_execute_load_enhanced(runtime->hook_registry, resolved_path, &hook_context, NULL, conditions);

      if (hook_load_result && hook_load_result->short_circuit) {
        MODULE_DEBUG_LOADER("Load hook provided content for: %s", resolved_path);

        // Use hook-provided content.
        //
        // Node.js load hooks return source as a string, ArrayBuffer or Uint8Array.
        // jsrt_extract_source_data() normalizes ALL of these into a NUL-terminated
        // C string in `source.string` (see hooks.c), so we must accept every source
        // type here — not just JSRT_HOOK_SOURCE_STRING. Restricting to STRING made
        // hooks that return `Buffer.from(code)` (e.g. drpy-node's esm-register.mjs,
        // which injects initEnv/getProxy into Cat sources) silently fall back to the
        // raw, unmodified file, losing the injected globals.
        if (hook_load_result->source.string) {
          // Hook-provided content arrives as a C string. NULL bytes inside the
          // original source may be truncated; acceptable for ESM text modules,
          // and CJS modules with NULL bytes are reloaded via the protocol
          // dispatcher below using binary length.
          file_result.data = strdup(hook_load_result->source.string);
          file_result.size = strlen(file_result.data);
          file_result.error = JSRT_READ_FILE_OK;
          content_loaded_by_hook = true;
        }

        jsrt_hook_load_result_free(hook_load_result);
      } else if (hook_load_result) {
        jsrt_hook_load_result_free(hook_load_result);
      }
    }

    // If no hook provided content, use protocol dispatcher
    if (!content_loaded_by_hook) {
      file_result = jsrt_load_content_by_protocol(resolved_path);
      if (file_result.error != JSRT_READ_FILE_OK) {
        jsrt_module_throw_error(ctx, JSRT_MODULE_LOAD_FAILED, "Failed to load module '%s': %s",
                                specifier ? specifier : resolved_path, JSRT_ReadFileErrorToString(file_result.error));
        return NULL;
      }
    }

    MODULE_DEBUG_LOADER("Loaded content for %s (%zu bytes)", resolved_path, file_result.size);

    // Normalize path (remove ./ components that confuse package.json lookup)
    char* normalized_path = (char*)resolved_path;  // resolved_path is const; we never mutate it here
    if (strstr(resolved_path, "/./")) {
      char* clean = malloc(strlen(resolved_path) + 1);
      if (clean) {
        const char* src = resolved_path;
        char* dst = clean;
        while (*src) {
          if (src[0] == '/' && src[1] == '.' && src[2] == '/') {
            src += 2; // skip "/."
          } else {
            *dst++ = *src++;
          }
        }
        *dst = '\0';
        normalized_path = clean;
      }
    }

    // Detect module format - check if this is a CommonJS module
    JSRT_ModuleFormat format = jsrt_detect_module_format(ctx, normalized_path, file_result.data, file_result.size);

    if (format == JSRT_MODULE_FORMAT_COMMONJS) {
      MODULE_DEBUG_LOADER("Detected CommonJS module, wrapping as ESM: %s", normalized_path);

      // For CJS modules, reload content directly from protocol dispatcher if it
      // was loaded via load hook. Load hook content may be truncated because
      // hook-provided strings are C strings (NULL-terminated), which lose data
      // at NULL bytes (e.g., pinyin dictionary files contain NULL bytes).
      // Direct protocol dispatcher loading uses binary length (file_result.size)
      // and correctly handles NULL bytes.
      if (content_loaded_by_hook) {
        JSRT_ReadFileResultFree(&file_result);
        file_result = jsrt_load_content_by_protocol(normalized_path);
        if (file_result.error != JSRT_READ_FILE_OK) {
          if (normalized_path != resolved_path) free(normalized_path);
          jsrt_module_throw_error(ctx, JSRT_MODULE_LOAD_FAILED, "Failed to reload CJS module '%s': %s",
                                  normalized_path, JSRT_ReadFileErrorToString(file_result.error));
          return NULL;
        }
        MODULE_DEBUG_LOADER("Reloaded CJS content directly (%zu bytes)", file_result.size);
      }

      // Build a CJS-to-ESM wrapper
      // Escape the path for use in a JS string
      size_t escaped_len = strlen(normalized_path) * 2 + 1;
      char* escaped_path = malloc(escaped_len);
      if (!escaped_path) {
        JSRT_ReadFileResultFree(&file_result);
        JS_ThrowOutOfMemory(ctx);
        return NULL;
      }
      char* dst = escaped_path;
      for (const char* src = normalized_path; *src; src++) {
        if (*src == '\\') { *dst++ = '\\'; *dst++ = '\\'; }
        else if (*src == '"') { *dst++ = '\\'; *dst++ = '"'; }
        else if (*src == '\n') { *dst++ = '\\'; *dst++ = 'n'; }
        else { *dst++ = *src; }
      }
      *dst = '\0';

      // Scan CJS source for named exports
      char* module_dir = get_module_dir(normalized_path);
      char* named_exports = scan_cjs_named_exports(file_result.data, file_result.size, module_dir, 0);
      free(module_dir);

      // Generate wrapper with default export and optional named exports
      size_t wrapper_size = 768 + strlen(escaped_path) * 2;
      if (named_exports) {
        wrapper_size += strlen(named_exports) + 64;
      }
      char* wrapper_code = malloc(wrapper_size);
      if (!wrapper_code) {
        free(escaped_path);
        free(named_exports);
        if (normalized_path != resolved_path) free(normalized_path);
        JSRT_ReadFileResultFree(&file_result);
        JS_ThrowOutOfMemory(ctx);
        return NULL;
      }

      if (named_exports) {
        snprintf(wrapper_code, wrapper_size,
          "// Auto-generated ESM wrapper for CommonJS module: %s\n"
          "const __cjs = require(\"%s\");\n"
          "// Node interop: babel/ts CJS sets __esModule and puts the real\n"
          "// default in exports.default; plain CJS default is the whole exports.\n"
          "export default (__cjs && __cjs.__esModule && Object.prototype.hasOwnProperty.call(__cjs, 'default')) ? __cjs.default : __cjs;\n"
          "export const { %s } = __cjs;\n",
          normalized_path, escaped_path, named_exports);
      } else {
        snprintf(wrapper_code, wrapper_size,
          "// Auto-generated ESM wrapper for CommonJS module: %s\n"
          "const __cjs = require(\"%s\");\n"
          "// Node interop: babel/ts CJS sets __esModule and puts the real\n"
          "// default in exports.default; plain CJS default is the whole exports.\n"
          "export default (__cjs && __cjs.__esModule && Object.prototype.hasOwnProperty.call(__cjs, 'default')) ? __cjs.default : __cjs;\n",
          normalized_path, escaped_path);
      }

      free(escaped_path);
      free(named_exports);
      if (normalized_path != resolved_path) free(normalized_path);
      JSRT_ReadFileResultFree(&file_result);

      size_t wrapper_len = strlen(wrapper_code);
      compiled_bytecode = JS_Eval(ctx, wrapper_code, wrapper_len, resolved_path,
                                  JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
      free(wrapper_code);

      if (JS_IsException(compiled_bytecode)) {
        MODULE_DEBUG_ERROR("Failed to compile CJS wrapper: %s", resolved_path);
        return NULL;
      }
    } else {
      if (normalized_path != resolved_path) free(normalized_path);
      // Compile as ES module
      compiled_bytecode = JS_Eval(ctx, file_result.data, file_result.size, resolved_path,
                                  JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);

      JSRT_ReadFileResultFree(&file_result);

      if (JS_IsException(compiled_bytecode)) {
        MODULE_DEBUG_ERROR("Failed to compile ES module: %s", resolved_path);
        return NULL;
      }

      // Store compiled bytecode in cache
      if (compile_cache_enabled) {
        if (!jsrt_compile_cache_store(ctx, compile_cache, resolved_path, compiled_bytecode)) {
          MODULE_DEBUG_LOADER("Compile cache store failed for %s", resolved_path);
        }
      }
    }
  }

  if (JS_IsException(compiled_bytecode)) {
    MODULE_DEBUG_ERROR("Failed to compile ES module: %s", resolved_path);
    return NULL;
  }

  // Get the module definition from the compiled function
  // When JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY is used,
  // QuickJS returns a special value containing the JSModuleDef pointer
  JSModuleDef* module = (JSModuleDef*)JS_VALUE_GET_PTR(compiled_bytecode);
  if (!module) {
    MODULE_DEBUG_ERROR("Failed to extract module definition: %s", resolved_path);
    JS_FreeValue(ctx, compiled_bytecode);
    jsrt_module_throw_error(ctx, JSRT_MODULE_LOAD_FAILED, "Failed to extract module definition from '%s'",
                            resolved_path);
    return NULL;
  }

  // Set up import.meta BEFORE evaluation. The module body may access
  // import.meta (e.g. import.meta.url) during execution, so it must be
  // available before JS_EvalFunction runs the module body.
  if (jsrt_setup_import_meta(ctx, module, loader, resolved_path) != 0) {
    MODULE_DEBUG_ERROR("Failed to setup import.meta for: %s", resolved_path);
    JS_FreeValue(ctx, compiled_bytecode);
    // Ensure an exception is set
    JSValue exception = JS_GetException(ctx);
    if (JS_IsUninitialized(exception) || JS_IsNull(exception)) {
      jsrt_module_throw_error(ctx, JSRT_MODULE_LOAD_FAILED, "Failed to setup import.meta for '%s'", resolved_path);
    } else {
      // Re-throw the exception
      JS_Throw(ctx, exception);
    }
    return NULL;
  }

  if (evaluate) {
    // Instantiate and evaluate the module body.
    //
    // This is required when the caller intends to read the module's
    // exports (e.g. require()-ing an ESM module, or loading an ESM module
    // through jsrt_load_module to obtain its namespace as a value).
    //
    // Without evaluation the module's var_refs are not allocated
    // (js_resolve_module runs during JS_EvalFunction), so a subsequent
    // JS_GetModuleNamespace call would dereference a NULL var_refs pointer
    // inside js_build_module_ns and crash with SIGSEGV.
    //
    // JS_EvalFunction consumes the bytecode value (it decrements its
    // refcount), so we must clear our local reference afterwards to avoid
    // a double-free.
    JSValue eval_result = JS_EvalFunction(ctx, compiled_bytecode);
    compiled_bytecode = JS_UNDEFINED;
    if (JS_IsException(eval_result)) {
      MODULE_DEBUG_ERROR("Failed to evaluate ES module: %s", resolved_path);
      // The exception is already set on the context by JS_EvalFunction.
      JS_FreeValue(ctx, eval_result);
      return NULL;
    }
    JS_FreeValue(ctx, eval_result);

    // Run pending jobs so that any async work queued during module
    // evaluation (including top-level await) completes before we read
    // the module namespace.
    JSRuntime* rt = JS_GetRuntime(ctx);
    for (int i = 0; i < 10; i++) {
      if (!JS_IsJobPending(rt)) {
        break;
      }
      JSContext* job_ctx = ctx;
      if (JS_ExecutePendingJob(rt, &job_ctx) < 0) {
        MODULE_DEBUG_ERROR("Pending job failed during ES module evaluation: %s", resolved_path);
        break;
      }
    }

    MODULE_DEBUG_LOADER("Successfully loaded and evaluated ES module: %s", resolved_path);
  } else {
    // Only compiled: QuickJS will instantiate and evaluate the module
    // later, as part of the importing parent module's evaluation
    // (JS_EvalFunction on the parent triggers js_resolve_module which
    // calls back into jsrt_esm_loader_callback for each import).
    // Free the compiled bytecode; the module definition itself is owned
    // by QuickJS's internal module table and remains valid.
    JS_FreeValue(ctx, compiled_bytecode);
    compiled_bytecode = JS_UNDEFINED;

    MODULE_DEBUG_LOADER("Successfully loaded ES module: %s", resolved_path);
  }

  if (module) {
    jsrt_esm_module_store(resolved_path, module);
  }
  return module;
}

/**
 * Get exports from ES module with CommonJS interoperability wrapper
 */
JSValue jsrt_get_esm_exports_cached(JSContext* ctx, JSModuleDef* module, const char* resolved_path) {
  if (!ctx || !module || !resolved_path) {
    return JS_EXCEPTION;
  }

  JSRT_EsmModuleEntry* entry = jsrt_esm_module_find(resolved_path);
  if (entry && !JS_IsUndefined(entry->wrapper)) {
    return JS_DupValue(ctx, entry->wrapper);
  }

  JSValue wrapper = jsrt_get_esm_exports(ctx, module);
  if (JS_IsException(wrapper)) {
    return wrapper;
  }
  if (entry) {
    entry->wrapper = JS_DupValue(ctx, wrapper);
  }
  return wrapper;
}

JSValue jsrt_get_esm_exports(JSContext* ctx, JSModuleDef* module) {
  if (!ctx || !module) {
    return JS_EXCEPTION;
  }

  MODULE_DEBUG_LOADER("Getting exports from ES module with interoperability wrapper");

  JSValue ns = JS_GetModuleNamespace(ctx, module);
  if (JS_IsException(ns)) {
    MODULE_DEBUG_ERROR("Failed to get module namespace");
    return JS_EXCEPTION;
  }

  /*
   * The namespace object *is* the live view of the module's exports: reading
   * `ns.n` evaluates the module's variable at that moment.
   *
   * Copying the properties into a plain object (the previous behaviour)
   * froze the values, so `m.inc(); m.n` still showed the old number, and
   * every load produced a different object identity.
   *
   * A module namespace is an exotic object that cannot carry the extra
   * "default" convenience property the CommonJS interop wants, so the
   * wrapper is created *with the namespace as its prototype*: reads of the
   * exported names go through the prototype chain and stay live, while the
   * wrapper itself can hold "default" and the named exports of a default
   * object.
   */
  JSValue exports_wrapper = JS_NewObjectProto(ctx, ns);
  if (JS_IsException(exports_wrapper)) {
    JS_FreeValue(ctx, ns);
    return JS_EXCEPTION;
  }

  JSPropertyEnum* props = NULL;
  uint32_t prop_count = 0;
  JSPropertyEnum* default_props = NULL;
  uint32_t default_prop_count = 0;

  if (JS_GetOwnPropertyNames(ctx, &props, &prop_count, ns, JS_GPN_STRING_MASK | JS_GPN_SYMBOL_MASK) < 0) {
    goto fail;
  }

  /*
   * The named exports are reachable through the prototype (the namespace),
   * which keeps them live. They are deliberately NOT copied onto the
   * wrapper: a copy would freeze the value at load time and break the
   * live-binding semantics.
   */

  for (uint32_t i = 0; i < prop_count; i++) {
    JS_FreeAtom(ctx, props[i].atom);
  }
  js_free(ctx, props);
  props = NULL;

  JSValue default_export = JS_GetPropertyStr(ctx, ns, "default");
  if (JS_IsException(default_export)) {
    goto fail;
  }

  if (JS_IsUndefined(default_export)) {
    if (JS_SetPropertyStr(ctx, exports_wrapper, "default", JS_DupValue(ctx, ns)) < 0) {
      JS_FreeValue(ctx, default_export);
      goto fail;
    }
  } else {
    if (JS_SetPropertyStr(ctx, exports_wrapper, "default", JS_DupValue(ctx, default_export)) < 0) {
      JS_FreeValue(ctx, default_export);
      goto fail;
    }

    if (JS_IsObject(default_export)) {
      if (JS_GetOwnPropertyNames(ctx, &default_props, &default_prop_count, default_export, JS_GPN_STRING_MASK) < 0) {
        JS_FreeValue(ctx, default_export);
        goto fail;
      }

      for (uint32_t i = 0; i < default_prop_count; i++) {
        JSValue existing = JS_GetProperty(ctx, exports_wrapper, default_props[i].atom);
        if (JS_IsException(existing)) {
          JS_FreeValue(ctx, default_export);
          goto fail;
        }

        bool already_defined = !JS_IsUndefined(existing);
        JS_FreeValue(ctx, existing);

        if (already_defined) {
          continue;
        }

        JSValue prop_value = JS_GetProperty(ctx, default_export, default_props[i].atom);
        if (JS_IsException(prop_value)) {
          JS_FreeValue(ctx, default_export);
          goto fail;
        }

        if (!JS_IsUndefined(prop_value)) {
          if (JS_SetProperty(ctx, exports_wrapper, default_props[i].atom, JS_DupValue(ctx, prop_value)) < 0) {
            JS_FreeValue(ctx, prop_value);
            JS_FreeValue(ctx, default_export);
            goto fail;
          }
        }

        JS_FreeValue(ctx, prop_value);
      }

      for (uint32_t i = 0; i < default_prop_count; i++) {
        JS_FreeAtom(ctx, default_props[i].atom);
      }
      js_free(ctx, default_props);
      default_props = NULL;
    }

    JS_FreeValue(ctx, default_export);
  }

  JS_FreeValue(ctx, ns);

  MODULE_DEBUG_LOADER("Successfully created exports wrapper");
  return exports_wrapper;

fail:
  if (props) {
    for (uint32_t i = 0; i < prop_count; i++) {
      JS_FreeAtom(ctx, props[i].atom);
    }
    js_free(ctx, props);
  }

  if (default_props) {
    for (uint32_t i = 0; i < default_prop_count; i++) {
      JS_FreeAtom(ctx, default_props[i].atom);
    }
    js_free(ctx, default_props);
  }

  JS_FreeValue(ctx, exports_wrapper);
  JS_FreeValue(ctx, ns);
  return JS_EXCEPTION;
}

/**
 * QuickJS module normalize callback (bridge to new system)
 *
 * This function is called by QuickJS to normalize (resolve) ES module specifiers.
 * It bridges the old JSRT_StdModuleNormalize API to the new path resolver.
 */
// Forward declaration for node module check
#ifdef JSRT_NODE_COMPAT
extern bool JSRT_IsNodeModule(const char* name);
extern bool is_absolute_path(const char* path);
extern bool is_relative_path(const char* path);
#endif

char* jsrt_esm_normalize_callback(JSContext* ctx, const char* module_base_name, const char* module_name, void* opaque) {
  MODULE_DEBUG_RESOLVER("=== ESM Normalize: '%s' from base '%s' ===", module_name,
                        module_base_name ? module_base_name : "null");

  if (!module_name) {
    MODULE_DEBUG_ERROR("Module name is NULL");
    return NULL;
  }

#ifdef JSRT_NODE_COMPAT
  // Compact Node mode: check bare name as node module for ES modules
  JSRT_Runtime* rt = (JSRT_Runtime*)opaque;
  if (rt && rt->compact_node_mode && !is_absolute_path(module_name) && !is_relative_path(module_name) &&
      JSRT_IsNodeModule(module_name)) {
    MODULE_DEBUG_RESOLVER("Compact Node mode (ESM): resolving '%s' as 'node:%s'", module_name, module_name);
    /* [qjs-malloc-compat] 返回值由 QuickJS 用 js_free() 释放，必须用 js_malloc 分配 */
    size_t prefixed_len = strlen(module_name) + 6;
    char* prefixed = (char*)js_malloc(ctx, prefixed_len);
    if (prefixed) {
      snprintf(prefixed, prefixed_len, "node:%s", module_name);
      return prefixed;
    }
  }
#endif

  // CRITICAL FIX: Convert relative base path to absolute path
  // When QuickJS loads a module directly (e.g., jsrt test.mjs), it may pass
  // a relative filename as module_base_name. For bare specifiers like 'hono',
  // the npm resolver needs an absolute base path to locate node_modules.
  // A base that is a URL (contains "://", e.g. file:///.../alist.js?v=hash)
  // is already absolute: is_absolute_path() only recognises leading '/', so
  // without this guard a file:// base gets prefixed with cwd, producing bogus
  // paths like <cwd>/file:///... and breaking relative imports from such a
  // module (Node resolves relative specifiers against the URL's path).
  char* absolute_base = NULL;
  if (module_base_name && !is_absolute_path(module_base_name) &&
      !strstr(module_base_name, "://")) {
    // Get current working directory
    char cwd[4096];
    if (getcwd(cwd, sizeof(cwd))) {
      // Join cwd with relative base path
      size_t len = strlen(cwd) + strlen(module_base_name) + 2;
      absolute_base = malloc(len);
      if (absolute_base) {
        snprintf(absolute_base, len, "%s/%s", cwd, module_base_name);
        MODULE_DEBUG_RESOLVER("Converted relative base '%s' to absolute '%s'", module_base_name, absolute_base);
      }
    } else {
      // getcwd() failed (e.g., Android sandbox). Try /proc/self/cwd as fallback.
      ssize_t rl = readlink("/proc/self/cwd", cwd, sizeof(cwd) - 1);
      if (rl > 0) {
        cwd[rl] = '\0';
        size_t len = strlen(cwd) + strlen(module_base_name) + 2;
        absolute_base = malloc(len);
        if (absolute_base) {
          snprintf(absolute_base, len, "%s/%s", cwd, module_base_name);
          MODULE_DEBUG_RESOLVER("Converted relative base '%s' to absolute '%s' (via /proc/self/cwd)", module_base_name, absolute_base);
        }
      }
    }
  }

  const char* resolved_base = absolute_base ? absolute_base : module_base_name;

  // Use the new path resolver
  JSRT_ResolvedPath* resolved = jsrt_resolve_path(ctx, module_name, resolved_base, true);

  // Free temporary absolute path
  if (absolute_base) {
    free(absolute_base);
  }

  if (!resolved || !resolved->resolved_path) {
    MODULE_DEBUG_ERROR("Failed to resolve ES module: %s", module_name);
    if (resolved) {
      jsrt_resolved_path_free(resolved);
    }
    // QuickJS expects a proper error to be set when returning NULL from normalize callback
    // Throw an error here to ensure the exception is properly set
    JS_ThrowReferenceError(ctx, "Cannot resolve module '%s'", module_name);
    return NULL;
  }

  // [qjs-malloc-compat] 返回值由 QuickJS 用 js_free() 释放，必须用 js_malloc 分配，
  // 不能 strdup（系统 malloc）——qjs_final 的 js_free 走 arena 分配器头部解析，
  // 释放系统指针会越界导致堆破坏。
  const char* rp = resolved->resolved_path;
  size_t result_len = strlen(rp) + 1;
  char* result = (char*)js_malloc(ctx, result_len);
  if (result) {
    memcpy(result, rp, result_len);
  }
  jsrt_resolved_path_free(resolved);

  MODULE_DEBUG_RESOLVER("Resolved '%s' to '%s'", module_name, result);
  return result;
}

// Include standard module header for builtin module init functions
#include "../module.h"

// Forward declarations for HTTP and Node modules
#ifdef JSRT_NODE_COMPAT
extern JSModuleDef* JSRT_LoadNodeModule(JSContext* ctx, const char* module_name);
#endif
extern JSModuleDef* jsrt_load_http_module(JSContext* ctx, const char* module_name);
extern bool jsrt_is_http_url(const char* url);

/**
 * QuickJS module loader callback (bridge to new system)
 *
 * This function is called by QuickJS to load ES modules.
 * It bridges the old JSRT_StdModuleLoader API to the new ES module loader.
 */
JSModuleDef* jsrt_esm_loader_callback(JSContext* ctx, const char* module_name, void* opaque) {
  MODULE_DEBUG_LOADER("=== ESM Loader: '%s' ===", module_name);

  if (!module_name) {
    MODULE_DEBUG_ERROR("Module name is NULL");
    return NULL;
  }

  // Handle jsrt: builtin modules
  if (strncmp(module_name, "jsrt:", 5) == 0) {
    const char* std_module = module_name + 5;  // Skip "jsrt:" prefix

    if (strcmp(std_module, "assert") == 0) {
      JSModuleDef* m = JS_NewCModule(ctx, module_name, js_std_assert_init);
      if (m) {
        JS_AddModuleExport(ctx, m, "default");
      }
      return m;
    }

    if (strcmp(std_module, "process") == 0) {
      JSModuleDef* m = JS_NewCModule(ctx, module_name, js_std_process_module_init);
      if (m) {
        JS_AddModuleExport(ctx, m, "default");
      }
      return m;
    }

    if (strcmp(std_module, "ffi") == 0) {
      JSModuleDef* m = JS_NewCModule(ctx, module_name, js_std_ffi_init);
      if (m) {
        JS_AddModuleExport(ctx, m, "default");
      }
      return m;
    }

    JS_ThrowReferenceError(ctx, "Unknown std module '%s'", std_module);
    return NULL;
  }

#ifdef JSRT_NODE_COMPAT
  // Handle node: modules
  if (strncmp(module_name, "node:", 5) == 0) {
    const char* node_module = module_name + 5;  // Skip "node:" prefix
    return JSRT_LoadNodeModule(ctx, node_module);
  }
#endif

  // Handle HTTP/HTTPS modules
  if (jsrt_is_http_url(module_name)) {
    return jsrt_load_http_module(ctx, module_name);
  }

  // Get the module loader from runtime context
  // opaque should be JSRT_Runtime*
  JSRT_Runtime* rt = (JSRT_Runtime*)opaque;
  if (!rt || !rt->module_loader) {
    MODULE_DEBUG_ERROR("Module loader not available");
    JS_ThrowReferenceError(ctx, "Module loader not available");
    return NULL;
  }

  JSRT_ModuleLoader* loader = rt->module_loader;

  // Load the module using new ES module loader.
  // Pass evaluate=false: QuickJS will instantiate and evaluate this module
  // itself as part of the importing parent module's evaluation, so we only
  // need to compile it here.
  JSModuleDef* module = jsrt_load_esm_module(ctx, loader, module_name, module_name, false);

  if (!module) {
    MODULE_DEBUG_ERROR("Failed to load ES module: %s", module_name);
    // jsrt_load_esm_module should have already thrown an exception
    // If it didn't, throw a generic one
    JSValue exception = JS_GetException(ctx);
    if (JS_IsUninitialized(exception) || JS_IsNull(exception)) {
      JS_ThrowReferenceError(ctx, "Cannot find module '%s'", module_name);
    } else {
      // Re-throw the exception that was already set
      JS_Throw(ctx, exception);
    }
    return NULL;
  }

  MODULE_DEBUG_LOADER("Successfully loaded ES module: %s", module_name);
  return module;
}
