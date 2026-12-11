/**
 * Module Format Detector - Implementation
 */

#include "format_detector.h"
#include <stdlib.h>
#include <string.h>
#include "../../runtime.h"  // JSRT_Runtime (for module_loader / pkg_type_cache)
#include "../core/module_context.h"  // JSRT_ModuleLoader definition
#include "../resolver/package_json.h"
#include "../util/module_debug.h"
#include "../util/module_errors.h"
#include "content_analyzer.h"

/**
 * Get file extension from path
 * Returns pointer to extension (including dot) or NULL if no extension
 */
static const char* get_file_extension(const char* path) {
  if (!path) {
    return NULL;
  }

  // Find last dot and last path separator
  const char* last_dot = strrchr(path, '.');
  const char* last_sep = strrchr(path, '/');

#ifdef _WIN32
  const char* last_backslash = strrchr(path, '\\');
  if (last_backslash && (!last_sep || last_backslash > last_sep)) {
    last_sep = last_backslash;
  }
#endif

  // Extension must be after path separator (if any)
  if (last_dot && (!last_sep || last_dot > last_sep)) {
    return last_dot;
  }

  return NULL;
}

/**
 * Detect format based on file extension
 */
JSRT_ModuleFormat jsrt_detect_format_by_extension(const char* path) {
  if (!path) {
    MODULE_DEBUG_DETECTOR("Path is NULL");
    return JSRT_MODULE_FORMAT_UNKNOWN;
  }

  const char* ext = get_file_extension(path);
  if (!ext) {
    MODULE_DEBUG_DETECTOR("No extension found in path: %s", path);
    return JSRT_MODULE_FORMAT_UNKNOWN;
  }

  MODULE_DEBUG_DETECTOR("Extension detected: %s for path: %s", ext, path);

  // Check known extensions
  if (strcmp(ext, ".cjs") == 0) {
    MODULE_DEBUG_DETECTOR("Format: CommonJS (.cjs)");
    return JSRT_MODULE_FORMAT_COMMONJS;
  }

  if (strcmp(ext, ".mjs") == 0) {
    MODULE_DEBUG_DETECTOR("Format: ESM (.mjs)");
    return JSRT_MODULE_FORMAT_ESM;
  }

  if (strcmp(ext, ".json") == 0) {
    MODULE_DEBUG_DETECTOR("Format: JSON (.json)");
    return JSRT_MODULE_FORMAT_JSON;
  }

  if (strcmp(ext, ".js") == 0) {
    MODULE_DEBUG_DETECTOR("Format: Unknown (.js - needs further detection)");
    return JSRT_MODULE_FORMAT_UNKNOWN;
  }

  // Unknown extension
  MODULE_DEBUG_DETECTOR("Format: Unknown (unrecognized extension: %s)", ext);
  return JSRT_MODULE_FORMAT_UNKNOWN;
}

/**
 * Get directory path from file path
 * Returns newly allocated string (caller must free)
 */
static char* get_directory_path(const char* path) {
  if (!path) {
    return NULL;
  }

  // Find last path separator
  const char* last_sep = strrchr(path, '/');

#ifdef _WIN32
  const char* last_backslash = strrchr(path, '\\');
  if (last_backslash && (!last_sep || last_backslash > last_sep)) {
    last_sep = last_backslash;
  }
#endif

  if (!last_sep) {
    // No separator, use current directory
    return strdup(".");
  }

  // Extract directory part
  size_t dir_len = last_sep - path;
  if (dir_len == 0) {
    // Path starts with separator (e.g., "/file.js")
    return strdup("/");
  }

  char* dir = malloc(dir_len + 1);
  if (!dir) {
    return NULL;
  }

  memcpy(dir, path, dir_len);
  dir[dir_len] = '\0';
  return dir;
}

/**
 * Detect format using package.json "type" field
 */
JSRT_ModuleFormat jsrt_detect_format_by_package(JSContext* ctx, const char* path) {
  if (!ctx || !path) {
    MODULE_DEBUG_DETECTOR("Invalid arguments (ctx=%p, path=%p)", ctx, path);
    return JSRT_MODULE_FORMAT_UNKNOWN;
  }

  // Get directory path
  char* dir_path = get_directory_path(path);
  if (!dir_path) {
    MODULE_DEBUG_DETECTOR("Failed to get directory path for: %s", path);
    return JSRT_MODULE_FORMAT_UNKNOWN;
  }

  MODULE_DEBUG_DETECTOR("Looking for package.json from: %s", dir_path);

  // Fast path: cached (starting dir -> package.json type). Format detection
  // runs for EVERY module; without this cache each one re-walks up the tree
  // and re-reads/re-parses the same package.json.
  JSRT_PkgTypeCache* type_cache = NULL;
  JSRT_Runtime* rt = (JSRT_Runtime*)JS_GetContextOpaque(ctx);
  if (rt && rt->module_loader) {
    type_cache = rt->module_loader->pkg_type_cache;
  }

  char* cached_type = NULL;
  if (type_cache && jsrt_pkg_type_cache_get(type_cache, dir_path, &cached_type)) {
    free(dir_path);
    if (!cached_type) {
      MODULE_DEBUG_DETECTOR("package.json type: (cached none) -> UNKNOWN");
      return JSRT_MODULE_FORMAT_UNKNOWN;
    }
    if (strcmp(cached_type, "module") == 0) return JSRT_MODULE_FORMAT_ESM;
    if (strcmp(cached_type, "commonjs") == 0) return JSRT_MODULE_FORMAT_COMMONJS;
    return JSRT_MODULE_FORMAT_UNKNOWN;
  }

  // Cache miss: lightweight scan of just the top-level "type" field. This
  // avoids building the entire JSON object (exports/imports maps can be large)
  // when all format detection needs is one string. Fall back to the full
  // parser if the scanner cannot trust the structure.
  char* scanned_type = NULL;
  bool json_found = false;
  bool scanned = jsrt_pkg_scan_type(ctx, dir_path, &json_found, &scanned_type);

  const char* type_value = NULL;
  char* owned_type = NULL;  // from the full-parse fallback (pkg->type)

  if (scanned) {
    type_value = scanned_type;  // may be NULL (no type field) - still definitive
    MODULE_DEBUG_DETECTOR("package.json type (fast scan): %s", type_value ? type_value : "(none)");
  } else {
    // Fallback: full parse (rare - unusual JSON structure).
    JSRT_PackageJson* pkg = jsrt_parse_package_json(ctx, dir_path);
    if (pkg) {
      owned_type = pkg->type;         // transfer ownership of the strdup'd string
      pkg->type = NULL;               // prevent double free in jsrt_package_json_free
      type_value = owned_type;
      json_found = true;
      jsrt_package_json_free(pkg);
    }
    MODULE_DEBUG_DETECTOR("package.json type (full parse): %s", type_value ? type_value : "(none)");
  }

  // Store the result keyed by the original directory BEFORE freeing dir_path.
  // Cache both "found with type", "found without type" (NULL) and "not found"
  // (also NULL) so repeated lookups never re-walk the directory tree. Only
  // skip caching on a structural scan failure that fell back and still failed.
  if (type_cache && (json_found || scanned)) {
    jsrt_pkg_type_cache_put(type_cache, dir_path, type_value);
  }
  free(dir_path);

  JSRT_ModuleFormat format = JSRT_MODULE_FORMAT_UNKNOWN;
  if (type_value) {
    if (strcmp(type_value, "module") == 0) {
      MODULE_DEBUG_DETECTOR("package.json type: module -> ESM");
      format = JSRT_MODULE_FORMAT_ESM;
    } else if (strcmp(type_value, "commonjs") == 0) {
      MODULE_DEBUG_DETECTOR("package.json type: commonjs -> CommonJS");
      format = JSRT_MODULE_FORMAT_COMMONJS;
    } else {
      MODULE_DEBUG_DETECTOR("package.json type: unknown value '%s'", type_value);
    }
  } else {
    MODULE_DEBUG_DETECTOR("package.json has no type field");
  }

  free(scanned_type);
  free(owned_type);
  return format;
}

/**
 * Determine if content is ESM by testing compilation.
 *
 * ESM-specific syntax (import/export declarations, top-level await) is valid
 * in module mode but causes syntax errors in script mode. This function:
 * 1. Tries to compile as module (JS_EVAL_TYPE_MODULE)
 * 2. If module compilation succeeds, tries to compile as script (JS_EVAL_TYPE_GLOBAL)
 * 3. If module succeeds but script fails → ESM (has import/export declarations)
 * 4. If both succeed → not ESM (no ESM-specific syntax, likely CJS)
 * 5. If module fails → not ESM (syntax errors)
 *
 * This is more reliable than lexical analysis (content_analyzer) for minified
 * or complex code where regex literals can confuse the scanner by containing
 * quote characters that look like string delimiters.
 *
 * Uses JS_EVAL_FLAG_COMPILE_ONLY so no code is executed - pure syntax check.
 */
static bool is_likely_esm_by_compilation(JSContext* ctx, const char* content, size_t length,
                                         const char* filename) {
  if (!ctx || !content || length == 0) return false;

  /* Step 1: Try compiling as module */
  JSValue module_result =
      JS_Eval(ctx, content, length, filename, JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
  if (JS_IsException(module_result)) {
    /* Module compilation failed - has syntax errors, not valid ESM */
    JSValue exc = JS_GetException(ctx);
    JS_FreeValue(ctx, exc);
    MODULE_DEBUG_DETECTOR("Compilation test: module compilation failed -> not ESM");
    return false;
  }
  JS_FreeValue(ctx, module_result);

  /* Step 2: Try compiling as script */
  JSValue script_result =
      JS_Eval(ctx, content, length, filename, JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
  if (JS_IsException(script_result)) {
    /* Script compilation failed but module succeeded → has ESM-specific syntax */
    JSValue exc = JS_GetException(ctx);
    JS_FreeValue(ctx, exc);
    MODULE_DEBUG_DETECTOR("Compilation test: module OK, script FAIL -> ESM (has import/export)");
    return true;
  }
  JS_FreeValue(ctx, script_result);

  /* Both compiled successfully - no ESM-specific syntax (no import/export) */
  MODULE_DEBUG_DETECTOR("Compilation test: both module and script OK -> not ESM (likely CJS)");
  return false;
}

/**
 * Main format detection function
 */
JSRT_ModuleFormat jsrt_detect_module_format(JSContext* ctx, const char* path, const char* content,
                                            size_t content_length) {
  if (!path) {
    MODULE_DEBUG_ERROR("Path is NULL");
    return JSRT_MODULE_FORMAT_UNKNOWN;
  }

  MODULE_DEBUG_DETECTOR("Detecting format for: %s", path);

  // Special case: data: URIs are self-contained modules (RFC 2397).
  // Per Node.js standard behavior, data: URI modules have no associated
  // filesystem directory, so package.json lookup is not applicable.
  // Their format is determined solely by content analysis.
  // This must be checked before the extension/package.json steps because
  // base64 data may contain '/' characters that produce a meaningless
  // "directory path" which could coincidentally resolve to a real
  // package.json on the filesystem.
  if (strncmp(path, "data:", 5) == 0) {
    MODULE_DEBUG_DETECTOR("data: URI detected - using content analysis only");
    if (content && content_length > 0) {
      JSRT_ModuleFormat content_format = jsrt_analyze_content_format(content, content_length);
      if (content_format != JSRT_MODULE_FORMAT_UNKNOWN) {
        MODULE_DEBUG_DETECTOR("data: URI format from content: %s", jsrt_module_format_to_string(content_format));
        return content_format;
      }
    }
    // Default to ESM for data: URIs (most common use case for dynamic imports)
    MODULE_DEBUG_DETECTOR("data: URI defaulting to ESM");
    return JSRT_MODULE_FORMAT_ESM;
  }

  // Step 1: Check file extension first
  JSRT_ModuleFormat ext_format = jsrt_detect_format_by_extension(path);

  // If extension is definitive (.cjs, .mjs, .json), return immediately
  if (ext_format == JSRT_MODULE_FORMAT_COMMONJS || ext_format == JSRT_MODULE_FORMAT_ESM ||
      ext_format == JSRT_MODULE_FORMAT_JSON) {
    MODULE_DEBUG_DETECTOR("Definitive format from extension: %s", jsrt_module_format_to_string(ext_format));
    return ext_format;
  }

  // Step 2: For .js files or extensionless, check package.json
  if (ctx) {
    JSRT_ModuleFormat pkg_format = jsrt_detect_format_by_package(ctx, path);
    if (pkg_format != JSRT_MODULE_FORMAT_UNKNOWN) {
      MODULE_DEBUG_DETECTOR("Format from package.json: %s", jsrt_module_format_to_string(pkg_format));

      // Per Node.js standard: package.json "type": "module" is authoritative.
      // A .js file in a "type": "module" package is ALWAYS ESM, regardless of
      // content. UMD files (which check typeof exports === 'object') work
      // correctly in ESM mode because they fall through to the globalThis
      // assignment branch.
      //
      // The previous "double-check" logic (overriding ESM to CJS based on
      // content having module.exports) violated Node.js standard behavior
      // and broke UMD files like random-http-ua.js that rely on globalThis
      // assignment when loaded as ESM.
      return pkg_format;
    }
  }

  // Step 3: If we have content, analyze it with lexical scanner first
  // (fast path - catches most cases without invoking the full parser)
  if (content && content_length > 0) {
    JSRT_ModuleFormat content_format = jsrt_analyze_content_format(content, content_length);
    if (content_format != JSRT_MODULE_FORMAT_UNKNOWN) {
      MODULE_DEBUG_DETECTOR("Format from content analysis: %s", jsrt_module_format_to_string(content_format));
      return content_format;
    }
  }

  // Step 4: When lexical analysis is inconclusive, use the actual JavaScript
  // parser to determine if the content has ESM-specific syntax.
  //
  // This handles cases where the lexical scanner fails on complex/minified
  // code (e.g., regex literals containing quotes that confuse string-literal
  // detection). The parser-based test is authoritative: import/export
  // declarations are syntax errors in script mode but valid in module mode.
  //
  // Per Node.js standard behavior, when format cannot be determined by
  // extension or package.json, the presence of ESM syntax (import/export)
  // is the definitive indicator of an ES module.
  if (ctx && content && content_length > 0) {
    if (is_likely_esm_by_compilation(ctx, content, content_length, path)) {
      MODULE_DEBUG_DETECTOR("Format from compilation test: ESM");
      return JSRT_MODULE_FORMAT_ESM;
    }
  }

  // Step 5: Default to CommonJS (Node.js behavior for .js files)
  MODULE_DEBUG_DETECTOR("No format detected, defaulting to CommonJS");
  return JSRT_MODULE_FORMAT_COMMONJS;
}

/**
 * Convert format enum to string
 */
const char* jsrt_module_format_to_string(JSRT_ModuleFormat format) {
  switch (format) {
    case JSRT_MODULE_FORMAT_UNKNOWN:
      return "unknown";
    case JSRT_MODULE_FORMAT_COMMONJS:
      return "commonjs";
    case JSRT_MODULE_FORMAT_ESM:
      return "esm";
    case JSRT_MODULE_FORMAT_JSON:
      return "json";
    default:
      return "invalid";
  }
}
