/**
 * Package.json Parser Implementation
 */

#include "package_json.h"

#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#ifndef S_ISREG
#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
#endif
#endif

#include "../../runtime.h"          // JSRT_Runtime -> module_loader
#include "../core/module_context.h" // JSRT_ModuleLoader definition
#include "../../util/file.h"
#include "../../util/json.h"
#include "../util/module_debug.h"
#include "path_util.h"

// ---------------------------------------------------------------------------
// package.json "type" lookup cache
//
// Format detection walks up the directory tree to find the nearest
// package.json for EVERY module. In a typical Node project all files under
// the same directory resolve to the same package.json, so caching the
// (starting directory -> type) result avoids repeated stat + file read + JSON
// parse on the load hot path. Entries are plain C strings (no JSValue), so
// they are safe to keep alongside the module loader (freed with it) and never
// dangle across runtimes.
// ---------------------------------------------------------------------------
typedef struct JSRT_PkgTypeEntry {
  char* dir;      // starting directory (cache key)
  char* type;     // strdup of "module"/"commonjs", or NULL if none/unknown
  bool found;     // whether lookup was performed (distinguishes cached-NULL)
  struct JSRT_PkgTypeEntry* next;
} JSRT_PkgTypeEntry;

typedef struct JSRT_PkgRawEntry {
  char* path;     // package.json path (cache key)
  char* text;     // raw JSON text (NUL-terminated copy)
  struct JSRT_PkgRawEntry* next;
} JSRT_PkgRawEntry;

struct JSRT_PkgTypeCache {
  struct JSRT_PkgTypeEntry* head;
  struct JSRT_PkgRawEntry* raw_head;  // cache of raw package.json text
};

JSRT_PkgTypeCache* jsrt_pkg_type_cache_create(void) {
  JSRT_PkgTypeCache* c = (JSRT_PkgTypeCache*)calloc(1, sizeof(JSRT_PkgTypeCache));
  return c;
}

void jsrt_pkg_type_cache_free(JSRT_PkgTypeCache* c) {
  if (!c) return;
  JSRT_PkgTypeEntry* e = c->head;
  while (e) {
    JSRT_PkgTypeEntry* next = e->next;
    free(e->dir);
    free(e->type);
    free(e);
    e = next;
  }
  JSRT_PkgRawEntry* r = c->raw_head;
  while (r) {
    JSRT_PkgRawEntry* next = r->next;
    free(r->path);
    free(r->text);
    free(r);
    r = next;
  }
  free(c);
}

// Raw package.json text cache: avoids repeated stat+fopen+fseek+ftell+fread
// for the same package.json (exports + main + type may each request it).
const char* jsrt_pkg_cache_get_raw(JSRT_PkgTypeCache* c, const char* path) {
  if (!c || !path) return NULL;
  for (JSRT_PkgRawEntry* r = c->raw_head; r; r = r->next) {
    if (strcmp(r->path, path) == 0) return r->text;
  }
  return NULL;
}

void jsrt_pkg_cache_put_raw(JSRT_PkgTypeCache* c, const char* path, const char* text) {
  if (!c || !path || !text) return;
  // Update existing entry if present.
  for (JSRT_PkgRawEntry* r = c->raw_head; r; r = r->next) {
    if (strcmp(r->path, path) == 0) {
      free(r->text);
      r->text = strdup(text);
      return;
    }
  }
  JSRT_PkgRawEntry* r = (JSRT_PkgRawEntry*)calloc(1, sizeof(JSRT_PkgRawEntry));
  if (!r) return;
  r->path = strdup(path);
  r->text = strdup(text);
  r->next = c->raw_head;
  c->raw_head = r;
}

// Get the package cache attached to the current context's loader (may be NULL).
static JSRT_PkgTypeCache* jsrt_pkg_cache_from_ctx(JSContext* ctx) {
  JSRT_Runtime* rt = (JSRT_Runtime*)JS_GetContextOpaque(ctx);
  return (rt && rt->module_loader) ? rt->module_loader->pkg_type_cache : NULL;
}

// Look up cached type for a directory. Returns true on hit (including a
// cached "no type" result, where *type is set to NULL).
bool jsrt_pkg_type_cache_get(JSRT_PkgTypeCache* c, const char* dir, char** type) {
  if (!c || !dir) return false;
  for (JSRT_PkgTypeEntry* e = c->head; e; e = e->next) {
    if (strcmp(e->dir, dir) == 0) {
      *type = e->type;  // may be NULL
      return true;
    }
  }
  return false;
}

void jsrt_pkg_type_cache_put(JSRT_PkgTypeCache* c, const char* dir, const char* type) {
  if (!c || !dir) return;
  // Avoid duplicates (shouldn't happen, but keep it correct).
  for (JSRT_PkgTypeEntry* e = c->head; e; e = e->next) {
    if (strcmp(e->dir, dir) == 0) {
      free(e->type);
      e->type = type ? strdup(type) : NULL;
      e->found = true;
      return;
    }
  }
  JSRT_PkgTypeEntry* e = (JSRT_PkgTypeEntry*)calloc(1, sizeof(JSRT_PkgTypeEntry));
  if (!e) return;
  e->dir = strdup(dir);
  e->type = type ? strdup(type) : NULL;
  e->found = true;
  e->next = c->head;
  c->head = e;
}

// Helper to get string property from JSON object
static char* get_string_property(JSContext* ctx, JSValue obj, const char* prop_name) {
  if (JS_IsUndefined(obj) || JS_IsNull(obj))
    return NULL;

  JSValue prop = JS_GetPropertyStr(ctx, obj, prop_name);
  if (JS_IsUndefined(prop) || JS_IsNull(prop)) {
    JS_FreeValue(ctx, prop);
    return NULL;
  }

  if (!JS_IsString(prop)) {
    JS_FreeValue(ctx, prop);
    return NULL;
  }

  const char* str = JS_ToCString(ctx, prop);
  char* result = str ? strdup(str) : NULL;
  JS_FreeCString(ctx, str);
  JS_FreeValue(ctx, prop);

  return result;
}

JSRT_PackageJson* jsrt_parse_package_json_file(JSContext* ctx, const char* json_path) {
  if (!ctx || !json_path) {
    MODULE_DEBUG_RESOLVER("Cannot parse package.json: NULL ctx or path");
    return NULL;
  }

  MODULE_DEBUG_RESOLVER("Parsing package.json from '%s'", json_path);

  // Fast path: reuse raw package.json text cached earlier in this runtime.
  // The same package.json is requested by exports/main/type resolution for
  // every module in a package; the file I/O dominates load time.
  JSRT_PkgTypeCache* pkg_cache = jsrt_pkg_cache_from_ctx(ctx);
  const char* cached_raw = pkg_cache ? jsrt_pkg_cache_get_raw(pkg_cache, json_path) : NULL;

  const char* json_text = NULL;
  JSRT_ReadFileResult file_result = {0};
  if (cached_raw) {
    json_text = cached_raw;
  } else {
    file_result = JSRT_ReadFile(json_path);
    if (file_result.error != JSRT_READ_FILE_OK) {
      MODULE_DEBUG_RESOLVER("Failed to read package.json: %s", JSRT_ReadFileErrorToString(file_result.error));
      JSRT_ReadFileResultFree(&file_result);
      return NULL;
    }
    json_text = file_result.data;
    if (pkg_cache) jsrt_pkg_cache_put_raw(pkg_cache, json_path, json_text);
  }

  // Parse JSON (from cached text or freshly read buffer)
  JSValue json_obj = JSRT_ParseJSON(ctx, json_text);
  if (!cached_raw) JSRT_ReadFileResultFree(&file_result);

  if (JS_IsNull(json_obj) || JS_IsException(json_obj)) {
    MODULE_DEBUG_RESOLVER("Failed to parse package.json as JSON");
    JS_FreeValue(ctx, json_obj);
    return NULL;
  }

  // Allocate structure
  JSRT_PackageJson* pkg = (JSRT_PackageJson*)calloc(1, sizeof(JSRT_PackageJson));
  if (!pkg) {
    JS_FreeValue(ctx, json_obj);
    return NULL;
  }

  pkg->ctx = ctx;

  // Get directory path
  pkg->dir_path = jsrt_get_parent_directory(json_path);

  // Parse "type" field
  pkg->type = get_string_property(ctx, json_obj, "type");
  MODULE_DEBUG_RESOLVER("  type: %s", pkg->type ? pkg->type : "(not set)");

  // Parse "main" field
  pkg->main = get_string_property(ctx, json_obj, "main");
  MODULE_DEBUG_RESOLVER("  main: %s", pkg->main ? pkg->main : "(not set)");

  // Parse "module" field
  pkg->module = get_string_property(ctx, json_obj, "module");
  MODULE_DEBUG_RESOLVER("  module: %s", pkg->module ? pkg->module : "(not set)");

  // Parse "exports" field (keep as JSValue)
  pkg->exports = JS_GetPropertyStr(ctx, json_obj, "exports");
  if (JS_IsUndefined(pkg->exports)) {
    pkg->exports = JS_NULL;
  }

  // Parse "imports" field (keep as JSValue)
  pkg->imports = JS_GetPropertyStr(ctx, json_obj, "imports");
  if (JS_IsUndefined(pkg->imports)) {
    pkg->imports = JS_NULL;
  }

  JS_FreeValue(ctx, json_obj);

  MODULE_DEBUG_RESOLVER("Successfully parsed package.json from '%s'", json_path);
  return pkg;
}

JSRT_PackageJson* jsrt_parse_package_json(JSContext* ctx, const char* dir_path) {
  if (!ctx || !dir_path) {
    MODULE_DEBUG_RESOLVER("Cannot parse package.json: NULL ctx or dir_path");
    return NULL;
  }

  MODULE_DEBUG_RESOLVER("Searching for package.json starting from '%s'", dir_path);

  // Walk up directory tree looking for package.json
  char* current_dir = strdup(dir_path);
  if (!current_dir)
    return NULL;

  JSRT_PackageJson* result = NULL;

  while (current_dir && strlen(current_dir) > 1) {
    char* json_path = jsrt_path_join(current_dir, "package.json");
    if (!json_path)
      break;

    // Lightweight existence check. The old code used JSRT_ReadFile() here,
    // which did stat + fopen + fseek + ftell + malloc + fread just to test
    // existence, then jsrt_parse_package_json_file() read the SAME file again.
    // A stat() is all we need; the real read+parse happens once below.
    struct stat st;
    if (stat(json_path, &st) == 0 && S_ISREG(st.st_mode)) {
      MODULE_DEBUG_RESOLVER("Found package.json at '%s'", json_path);

      // Parse it (single read)
      result = jsrt_parse_package_json_file(ctx, json_path);
      free(json_path);
      break;
    }

    free(json_path);

    // Move up one directory
    char* parent = jsrt_get_parent_directory(current_dir);
    if (!parent || strcmp(parent, current_dir) == 0) {
      free(parent);
      break;
    }

    free(current_dir);
    current_dir = parent;
  }

  free(current_dir);

  if (!result) {
    MODULE_DEBUG_RESOLVER("No package.json found in directory tree from '%s'", dir_path);
  }

  return result;
}

// ---------------------------------------------------------------------------
// Lightweight top-level JSON string-field scanner.
//
// Reads one top-level string field (e.g. "type") without building a JS object.
// The scanner walks the top object level, and for each value it skips the whole
// value: strings are scanned with escape awareness, while nested objects and
// arrays are skipped with a brace/bracket depth counter (and their inner
// strings are still escape-scanned so a `}` inside a string cannot fool it).
//
// Returns true only when the input is a well-formed top-level object and the
// scan reached a definitive answer. `found_value` distinguishes "key present
// with a string value" from "no such key / key not a string". On any structural
// surprise it returns false so callers fall back to the full JSON parser.
// ---------------------------------------------------------------------------
static bool skip_json_string(const char* s, size_t len, size_t* pos) {
  // *pos points at the opening '"'. Advance past the closing '"'.
  size_t i = *pos;
  if (i >= len || s[i] != '"') return false;
  i++;
  while (i < len) {
    char c = s[i];
    if (c == '\\') {
      i += 2;  // skip escaped char (incl. \" and \\)
      continue;
    }
    if (c == '"') {
      *pos = i + 1;
      return true;
    }
    i++;
  }
  return false;
}

static void skip_json_ws(const char* s, size_t len, size_t* pos) {
  while (*pos < len) {
    char c = s[*pos];
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r') (*pos)++;
    else break;
  }
}

// Skip one JSON value starting at *pos. Handles strings, objects, arrays,
// and primitive tokens (numbers/true/false/null) terminated by , } ] or ws.
static bool skip_json_value(const char* s, size_t len, size_t* pos) {
  skip_json_ws(s, len, pos);
  if (*pos >= len) return false;
  char c = s[*pos];
  if (c == '"') return skip_json_string(s, len, pos);
  if (c == '{' || c == '[') {
    char open = c, close = (c == '{') ? '}' : ']';
    int depth = 0;
    size_t i = *pos;
    while (i < len) {
      char ch = s[i];
      if (ch == '"') {
        size_t tmp = i;
        if (!skip_json_string(s, len, &tmp)) return false;
        i = tmp;
        continue;
      }
      if (ch == open) depth++;
      else if (ch == close) {
        depth--;
        if (depth == 0) {
          *pos = i + 1;
          return true;
        }
      }
      i++;
    }
    return false;
  }
  // primitive: advance until a structural delimiter
  size_t i = *pos;
  while (i < len) {
    char ch = s[i];
    if (ch == ',' || ch == '}' || ch == ']' || ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') break;
    i++;
  }
  *pos = i;
  return true;
}

// Scan the top-level object for a string field with the given key.
// Returns true with a definitive answer; sets *found and *out accordingly.
static bool scan_top_string_field(const char* json, size_t len, const char* key,
                                  bool* found, char** out) {
  *found = false;
  *out = NULL;
  size_t pos = 0;
  skip_json_ws(json, len, &pos);
  if (pos >= len || json[pos] != '{') return false;  // not a top-level object
  pos++;
  size_t key_len = strlen(key);

  for (;;) {
    skip_json_ws(json, len, &pos);
    if (pos >= len) return false;
    if (json[pos] == '}') return true;  // ended object, key not found -> definitive
    if (json[pos] != '"') return false; // unexpected token -> fall back
    size_t ks = pos;
    if (!skip_json_string(json, len, &pos)) return false;
    // skip_json_string left pos just past the closing quote, which sits at
    // pos-1. The key text spans [ks+1, pos-2] inclusive, so its length is
    // (pos-1) - (ks+1) = pos - ks - 2. (type/main keys have no escapes.)
    size_t key_text_len = (pos - 1) - (ks + 1);
    bool key_match = (key_text_len == key_len) &&
                     (memcmp(json + ks + 1, key, key_len) == 0);
    skip_json_ws(json, len, &pos);
    if (pos >= len || json[pos] != ':') return false;
    pos++;
    skip_json_ws(json, len, &pos);

    if (key_match && pos < len && json[pos] == '"') {
      // Extract this string value (decode simple escapes).
      size_t vs = pos;
      if (!skip_json_string(json, len, &pos)) return false;
      // closing quote at pos-1; content spans [vs+1, pos-2], length pos-vs-2.
      size_t vlen = (pos - 1) - (vs + 1);
      char* val = (char*)malloc(vlen + 1);
      if (!val) return false;
      // For "type"/"main" values, escapes are extremely rare; copy bytes and
      // handle the common backslash escapes for correctness.
      size_t o = 0;
      for (size_t i = vs + 1; i + 1 <= pos - 1 && o < vlen; i++) {
        char ch = json[i];
        if (ch == '\\' && i + 1 < pos - 1) {
          char n = json[++i];
          switch (n) {
            case 'n': val[o++] = '\n'; break;
            case 'r': val[o++] = '\r'; break;
            case 't': val[o++] = '\t'; break;
            case '"': val[o++] = '"'; break;
            case '\\': val[o++] = '\\'; break;
            case '/': val[o++] = '/'; break;
            default: val[o++] = n; break;  // \uXXXX kept as 'uXXXX' proxy; type never uses it
          }
        } else {
          val[o++] = ch;
        }
      }
      val[o] = '\0';
      *found = true;
      *out = val;
      return true;
    }

    // Skip this value (could be nested exports/imports object).
    if (!skip_json_value(json, len, &pos)) return false;
    skip_json_ws(json, len, &pos);
    if (pos < len && json[pos] == ',') {
      pos++;
      continue;
    }
    if (pos < len && json[pos] == '}') return true;  // key absent -> definitive
    return false;
  }
}

bool jsrt_pkg_scan_type(JSContext* ctx, const char* dir_path, bool* json_found, char** out_type) {
  *json_found = false;
  *out_type = NULL;
  if (!ctx || !dir_path) return false;

  // Walk up the directory tree for the nearest package.json (same semantics
  // as jsrt_parse_package_json), reusing the raw-text cache.
  JSRT_PkgTypeCache* pkg_cache = jsrt_pkg_cache_from_ctx(ctx);
  char* current_dir = strdup(dir_path);
  if (!current_dir) return false;

  bool ok = false;
  while (current_dir && strlen(current_dir) > 1) {
    char* json_path = jsrt_path_join(current_dir, "package.json");
    if (!json_path) break;

    struct stat st;
    bool exists = (stat(json_path, &st) == 0 && S_ISREG(st.st_mode));
    if (exists) {
      const char* cached_raw = pkg_cache ? jsrt_pkg_cache_get_raw(pkg_cache, json_path) : NULL;
      JSRT_ReadFileResult fr = {0};
      const char* text = NULL;
      if (cached_raw) {
        text = cached_raw;
      } else {
        fr = JSRT_ReadFile(json_path);
        if (fr.error != JSRT_READ_FILE_OK) {
          JSRT_ReadFileResultFree(&fr);
          free(json_path);
          break;
        }
        text = fr.data;
        if (pkg_cache) jsrt_pkg_cache_put_raw(pkg_cache, json_path, text);
      }

      *json_found = true;
      bool type_found = false;
      ok = scan_top_string_field(text, strlen(text), "type", &type_found, out_type);
      (void)type_found;  // out_type is NULL when the key is absent

      if (!cached_raw) JSRT_ReadFileResultFree(&fr);
      free(json_path);
      break;
    }
    free(json_path);

    char* parent = jsrt_get_parent_directory(current_dir);
    if (!parent || strcmp(parent, current_dir) == 0) {
      free(parent);
      break;
    }
    free(current_dir);
    current_dir = parent;
  }
  free(current_dir);
  // If no package.json was found after walking the tree, that is itself a
  // definitive result (caller caches "no type"). Only structural parse
  // failures of a found file are left as ok=false for full-parse fallback.
  if (!*json_found) return true;
  return ok;
}

void jsrt_package_json_free(JSRT_PackageJson* pkg) {
  if (!pkg)
    return;

  free(pkg->type);
  free(pkg->main);
  free(pkg->module);
  free(pkg->dir_path);

  if (pkg->ctx) {
    JS_FreeValue(pkg->ctx, pkg->exports);
    JS_FreeValue(pkg->ctx, pkg->imports);
  }

  free(pkg);
}

bool jsrt_package_is_esm(const JSRT_PackageJson* pkg) {
  if (!pkg || !pkg->type)
    return false;

  return strcmp(pkg->type, "module") == 0;
}

char* jsrt_package_get_main(const JSRT_PackageJson* pkg, bool is_esm) {
  if (!pkg)
    return NULL;

  // Per Node.js standard module resolution:
  // 1. If "exports" field exists, use it (handled elsewhere)
  // 2. Use "main" field (for both ESM and CJS)
  // 3. Fall back to index.js
  //
  // The "module" field is NOT a Node.js standard - it's a bundler convention
  // (webpack/rollup). Node.js does NOT use it for resolution.
  // Using "module" field causes CJS-ESM interop issues because it may point
  // to an ESM version of a package that Node.js would normally load as CJS.
  if (pkg->main) {
    MODULE_DEBUG_RESOLVER("Using 'main' field: %s", pkg->main);
    return strdup(pkg->main);
  }

  MODULE_DEBUG_RESOLVER("No main field found");
  return NULL;
}

/* Recursively resolve conditional exports (handles nested conditions like import -> { types, default }) */
static char* resolve_conditional_export(JSContext* ctx, JSValue value, bool is_esm) {
  if (JS_IsString(value)) {
    const char* path = JS_ToCString(ctx, value);
    char* result = path ? strdup(path) : NULL;
    JS_FreeCString(ctx, path);
    return result;
  }
  if (!JS_IsObject(value)) return NULL;

  /* Try conditions in priority order; "types" is skipped (only for TypeScript).
   * Note: "browser" is intentionally omitted — Node.js does not use the
   * "browser" export condition; it is a bundler-only convention (webpack/rollup).
   * Including it causes packages like axios to resolve to their browser build
   * (which uses XMLHttpRequest) instead of the Node.js build. */
  const char* conditions[] = {is_esm ? "import" : "require", "node", "default", NULL};
  for (int i = 0; conditions[i]; i++) {
    JSValue cond_value = JS_GetPropertyStr(ctx, value, conditions[i]);
    if (JS_IsUndefined(cond_value) || JS_IsNull(cond_value)) {
      JS_FreeValue(ctx, cond_value);
      continue;
    }
    char* result = resolve_conditional_export(ctx, cond_value, is_esm);
    JS_FreeValue(ctx, cond_value);
    if (result) return result;
  }
  return NULL;
}

char* jsrt_package_resolve_exports(const JSRT_PackageJson* pkg, const char* subpath, bool is_esm) {
  if (!pkg || !subpath)
    return NULL;

  if (JS_IsNull(pkg->exports) || JS_IsUndefined(pkg->exports)) {
    MODULE_DEBUG_RESOLVER("No exports field in package.json");
    return NULL;
  }

  JSContext* ctx = pkg->ctx;

  // If exports is a string, it only matches "."
  if (JS_IsString(pkg->exports)) {
    if (strcmp(subpath, ".") == 0) {
      const char* export_path = JS_ToCString(ctx, pkg->exports);
      char* result = export_path ? strdup(export_path) : NULL;
      JS_FreeCString(ctx, export_path);
      MODULE_DEBUG_RESOLVER("Exports field is string: %s", result ? result : "NULL");
      return result;
    }
    return NULL;
  }

  // If exports is an object, look up the subpath
  if (!JS_IsObject(pkg->exports)) {
    MODULE_DEBUG_RESOLVER("Exports field is not object or string");
    return NULL;
  }

  // Look up the subpath
  JSValue export_value = JS_GetPropertyStr(ctx, pkg->exports, subpath);
  if (JS_IsUndefined(export_value)) {
    JS_FreeValue(ctx, export_value);

    // If subpath not found and it's the main entry ('.'), try 'default' export
    if (strcmp(subpath, ".") == 0) {
      MODULE_DEBUG_RESOLVER("Subpath '%s' not found in exports, trying 'default' export", subpath);
      export_value = JS_GetPropertyStr(ctx, pkg->exports, "default");
      if (JS_IsUndefined(export_value)) {
        JS_FreeValue(ctx, export_value);
        MODULE_DEBUG_RESOLVER("No 'default' export found either");
        return NULL;
      }
      MODULE_DEBUG_RESOLVER("Found 'default' export for main entry");
    } else {
      MODULE_DEBUG_RESOLVER("Subpath '%s' not found in exports", subpath);
      return NULL;
    }
  }

  char* result = NULL;

  // Use recursive conditional export resolver
  if (JS_IsString(export_value)) {
    const char* export_path = JS_ToCString(ctx, export_value);
    result = export_path ? strdup(export_path) : NULL;
    JS_FreeCString(ctx, export_path);
    MODULE_DEBUG_RESOLVER("Resolved exports['%s'] to: %s", subpath, result ? result : "NULL");
  } else if (JS_IsObject(export_value)) {
    result = resolve_conditional_export(ctx, export_value, is_esm);
    MODULE_DEBUG_RESOLVER("Resolved exports['%s'] (conditional) to: %s", subpath, result ? result : "NULL");
  }

  JS_FreeValue(ctx, export_value);
  return result;
}

char* jsrt_package_resolve_imports(const JSRT_PackageJson* pkg, const char* import_name) {
  if (!pkg || !import_name)
    return NULL;

  if (JS_IsNull(pkg->imports) || JS_IsUndefined(pkg->imports)) {
    MODULE_DEBUG_RESOLVER("No imports field in package.json");
    return NULL;
  }

  if (!JS_IsObject(pkg->imports)) {
    MODULE_DEBUG_RESOLVER("Imports field is not an object");
    return NULL;
  }

  JSContext* ctx = pkg->ctx;

  // Look up the import name
  JSValue import_value = JS_GetPropertyStr(ctx, pkg->imports, import_name);
  if (JS_IsUndefined(import_value)) {
    JS_FreeValue(ctx, import_value);
    MODULE_DEBUG_RESOLVER("Import '%s' not found in imports", import_name);
    return NULL;
  }

  char* result = NULL;

  // If it's a string, that's the resolved path
  if (JS_IsString(import_value)) {
    const char* import_path = JS_ToCString(ctx, import_value);
    result = import_path ? strdup(import_path) : NULL;
    JS_FreeCString(ctx, import_path);
    MODULE_DEBUG_RESOLVER("Resolved imports['%s'] to: %s", import_name, result ? result : "NULL");
  }
  // If it's an object, try "default" condition
  else if (JS_IsObject(import_value)) {
    JSValue default_value = JS_GetPropertyStr(ctx, import_value, "default");
    if (!JS_IsUndefined(default_value) && JS_IsString(default_value)) {
      const char* default_path = JS_ToCString(ctx, default_value);
      result = default_path ? strdup(default_path) : NULL;
      JS_FreeCString(ctx, default_path);
      MODULE_DEBUG_RESOLVER("Resolved imports['%s']['default'] to: %s", import_name, result ? result : "NULL");
    }
    JS_FreeValue(ctx, default_value);
  }

  JS_FreeValue(ctx, import_value);
  return result;
}
