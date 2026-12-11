/**
 * Package.json Parser
 *
 * Parses and caches package.json files for module resolution.
 */

#ifndef JSRT_MODULE_PACKAGE_JSON_H
#define JSRT_MODULE_PACKAGE_JSON_H

#include <quickjs.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct JSRT_PkgTypeCache JSRT_PkgTypeCache;

/**
 * Parsed package.json structure
 */
typedef struct {
  char* type;       // "module" or "commonjs"
  char* main;       // Main entry point (string)
  char* module;     // ES module entry point (string)
  JSValue exports;  // Exports map (JSON object or string)
  JSValue imports;  // Imports map (JSON object)
  char* dir_path;   // Directory containing package.json
  JSContext* ctx;   // Context for JSValue lifecycle
} JSRT_PackageJson;

/**
 * Parse package.json from a directory
 * Walks up directory tree to find nearest package.json
 * @param ctx JavaScript context
 * @param dir_path Starting directory path
 * @return Parsed package.json (caller must free with jsrt_package_json_free)
 * @note Returns NULL if no package.json found or parse error
 */
JSRT_PackageJson* jsrt_parse_package_json(JSContext* ctx, const char* dir_path);

/**
 * Parse package.json from exact path
 * @param ctx JavaScript context
 * @param json_path Exact path to package.json file
 * @return Parsed package.json (caller must free with jsrt_package_json_free)
 * @note Returns NULL if file doesn't exist or parse error
 */
JSRT_PackageJson* jsrt_parse_package_json_file(JSContext* ctx, const char* json_path);

/**
 * Free a package.json structure
 * @param pkg Package.json to free
 */
void jsrt_package_json_free(JSRT_PackageJson* pkg);

/**
 * package.json "type" lookup cache (plain C strings, no JSValue).
 * Attached to the module loader and freed with it.
 */
JSRT_PkgTypeCache* jsrt_pkg_type_cache_create(void);
void jsrt_pkg_type_cache_free(JSRT_PkgTypeCache* cache);
bool jsrt_pkg_type_cache_get(JSRT_PkgTypeCache* cache, const char* dir, char** type);
void jsrt_pkg_type_cache_put(JSRT_PkgTypeCache* cache, const char* dir, const char* type);

/**
 * Lightweight "type" field scan (no full JSON parse).
 *
 * Format detection only needs the top-level "type" string, but the generic
 * jsrt_parse_package_json() builds the entire JSON object (including large
 * exports/imports maps) just to read one field. This scanner walks the top
 * level of the JSON text with a depth counter, skipping nested objects and
 * arrays without allocating JSValues. On any malformed/unusual structure it
 * returns false so the caller can fall back to the full parser.
 *
 * @param ctx        JavaScript context (used only for the raw-text cache)
 * @param dir_path   Directory to start searching upward for package.json
 * @param json_found Set to true if a package.json file was located
 * @param out_type   Set to a malloc'd "module"/"commonjs"/other string, or NULL
 *                   if the type field is absent/not a string. Caller must free.
 * @return true if the lightweight scan produced a trustworthy result. When
 *         false, the caller should fall back to jsrt_parse_package_json().
 */
bool jsrt_pkg_scan_type(JSContext* ctx, const char* dir_path, bool* json_found, char** out_type);

/**
 * Check if package is ES module (type === "module")
 * @param pkg Package.json structure
 * @return true if ES module, false if CommonJS or unknown
 */
bool jsrt_package_is_esm(const JSRT_PackageJson* pkg);

/**
 * Get main entry point from package.json
 * Prefers "module" over "main" for ESM, "main" for CommonJS
 * @param pkg Package.json structure
 * @param is_esm Whether we're resolving for ESM
 * @return Entry point path relative to package root, or NULL if not found
 * @note Caller must free returned string
 */
char* jsrt_package_get_main(const JSRT_PackageJson* pkg, bool is_esm);

/**
 * Resolve exports field for a subpath
 * @param pkg Package.json structure
 * @param subpath Subpath to resolve (e.g., "." or "./array")
 * @param is_esm Whether we're resolving for ESM (for conditional exports)
 * @return Resolved path relative to package root, or NULL if not found
 * @note Caller must free returned string
 */
char* jsrt_package_resolve_exports(const JSRT_PackageJson* pkg, const char* subpath, bool is_esm);

/**
 * Lightweight conditional-exports resolver that reads only the raw
 * package.json text — it never builds the full JS object graph. This avoids a
 * complete JS_ParseJSON of every package.json just to resolve one subpath.
 *
 * Semantics are kept identical to jsrt_package_resolve_exports (condition
 * order require|import -> node -> default, null/undefined skipped, arrays and
 * non-string scalars treated as no-match, "." default-key fallback).
 *
 * @param ctx        JavaScript context (used for the raw-text cache).
 * @param json_path  Absolute path to package.json.
 * @param subpath    Export subpath ("." or "./sub").
 * @param is_esm     ESM vs CJS condition selection.
 * @param definitive Set true when the scanner reached a trustworthy answer;
 *                   false means the caller MUST fall back to full parsing.
 * @return malloc'd relative export path (caller frees), or NULL. When
 *         *definitive is true, NULL means "definitively no match".
 */
char* jsrt_exports_scan_fast(JSContext* ctx, const char* json_path,
                             const char* subpath, bool is_esm, bool* definitive);

/**
 * Resolve imports field for a package import
 * @param pkg Package.json structure
 * @param import_name Import name (e.g., "#internal/utils")
 * @return Resolved path relative to package root, or NULL if not found
 * @note Caller must free returned string
 */
char* jsrt_package_resolve_imports(const JSRT_PackageJson* pkg, const char* import_name);

#ifdef __cplusplus
}
#endif

#endif  // JSRT_MODULE_PACKAGE_JSON_H
