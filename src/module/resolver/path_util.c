/**
 * Path Utility Functions Implementation
 */

#include "path_util.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>  // For strncasecmp

#ifndef _WIN32
#include <unistd.h>
#endif

#include "../util/module_debug.h"

#ifdef _WIN32
#define PLATFORM_PATH_SEPARATOR '\\'
#define PLATFORM_PATH_SEPARATOR_STR "\\"
#else
#define PLATFORM_PATH_SEPARATOR '/'
#define PLATFORM_PATH_SEPARATOR_STR "/"
#endif

// ==== Path Separator Utilities ====

bool jsrt_is_path_separator(char c) {
  return c == '/' || c == '\\';
}

char* jsrt_find_last_separator(const char* path) {
  if (!path)
    return NULL;

  char* last_slash = strrchr(path, '/');
  char* last_backslash = strrchr(path, '\\');

  if (last_slash && last_backslash) {
    return (last_slash > last_backslash) ? last_slash : last_backslash;
  } else if (last_slash) {
    return last_slash;
  } else {
    return last_backslash;
  }
}

// ==== Path Manipulation ====

char* jsrt_normalize_path(const char* path) {
  if (!path)
    return NULL;

  size_t len = strlen(path);
  char* normalized = (char*)malloc(len + 1);
  if (!normalized)
    return NULL;

  // Convert path separators to platform-specific ones
  for (size_t i = 0; i < len; i++) {
#ifdef _WIN32
    if (path[i] == '/')
      normalized[i] = '\\';
    else
      normalized[i] = path[i];
#else
    if (path[i] == '\\')
      normalized[i] = '/';
    else
      normalized[i] = path[i];
#endif
  }
  normalized[len] = '\0';

  MODULE_DEBUG_RESOLVER("Normalized '%s' to '%s'", path, normalized);
  return normalized;
}

char* jsrt_get_parent_directory(const char* path) {
  if (!path)
    return NULL;

  char* normalized = jsrt_normalize_path(path);
  if (!normalized)
    return NULL;

  char* last_sep = jsrt_find_last_separator(normalized);
  if (last_sep && last_sep != normalized) {
    // Normal case: found separator not at beginning
    *last_sep = '\0';
    MODULE_DEBUG_RESOLVER("Parent of '%s' is '%s'", path, normalized);
    return normalized;
  } else if (last_sep == normalized) {
    // Path is at root (e.g., "/file" -> "/")
    normalized[1] = '\0';
    MODULE_DEBUG_RESOLVER("Parent of '%s' is '%s' (root)", path, normalized);
    return normalized;
  } else {
    // No separator found, return current directory
    free(normalized);
    MODULE_DEBUG_RESOLVER("Parent of '%s' is '.' (no separator)", path);
    return strdup(".");
  }
}

char* jsrt_path_join(const char* dir, const char* file) {
  if (!dir || !file)
    return NULL;

  size_t dir_len = strlen(dir);
  size_t file_len = strlen(file);

  // Check if dir already ends with separator
  bool has_trailing_sep = (dir_len > 0 && jsrt_is_path_separator(dir[dir_len - 1]));

  // Calculate total length: dir + separator (if needed) + file + null terminator
  size_t total_len = dir_len + file_len + (has_trailing_sep ? 0 : 1) + 1;
  char* result = (char*)malloc(total_len);
  if (!result)
    return NULL;

  // Build the joined path using snprintf for safety
  if (!has_trailing_sep) {
    snprintf(result, total_len, "%s%s%s", dir, PLATFORM_PATH_SEPARATOR_STR, file);
  } else {
    snprintf(result, total_len, "%s%s", dir, file);
  }

  // Normalize the result
  char* normalized = jsrt_normalize_path(result);
  free(result);

  MODULE_DEBUG_RESOLVER("Joined '%s' + '%s' = '%s'", dir, file, normalized);
  return normalized;
}

// ==== Path Type Checking ====

bool jsrt_is_absolute_path(const char* path) {
  if (!path)
    return false;

#ifdef _WIN32
  // Windows: starts with drive letter (C:) or UNC path (\\) or single separator
  return (strlen(path) >= 3 && path[1] == ':' && jsrt_is_path_separator(path[2])) ||
         (strlen(path) >= 2 && path[0] == '\\' && path[1] == '\\') || jsrt_is_path_separator(path[0]);
#else
  // Unix: starts with /
  return path[0] == '/';
#endif
}

bool jsrt_is_relative_path(const char* path) {
  if (!path)
    return false;

  // Check for exactly "." (current directory) or ".." (parent directory)
  if (strcmp(path, ".") == 0 || strcmp(path, "..") == 0) {
    return true;
  }

  // Check for ./ or ../
  return (path[0] == '.' && (jsrt_is_path_separator(path[1]) || (path[1] == '.' && jsrt_is_path_separator(path[2]))));
}

char* jsrt_resolve_symlink(const char* path) {
  if (!path)
    return NULL;

#ifdef _WIN32
  // Windows doesn't have realpath, just return a copy
  // TODO: Consider using GetFinalPathNameByHandle for Windows symlink resolution
  MODULE_DEBUG_RESOLVER("Symlink resolution not supported on Windows, returning copy: %s", path);
  return strdup(path);
#else
  // Use realpath to resolve symlinks on Unix systems
  char* resolved = realpath(path, NULL);
  if (resolved) {
    MODULE_DEBUG_RESOLVER("Resolved symlink '%s' to '%s'", path, resolved);
    return resolved;
  } else {
    // If realpath fails (e.g., file doesn't exist), return a copy
    MODULE_DEBUG_RESOLVER("realpath failed for '%s', returning copy", path);
    return strdup(path);
  }
#endif
}

char* jsrt_resolve_relative_path(const char* base_path, const char* relative_path) {
  if (!base_path || !relative_path)
    return NULL;

  MODULE_DEBUG_RESOLVER("Resolving '%s' relative to '%s'", relative_path, base_path);

  // Normalize a file:// URL base into a plain filesystem path before computing
  // the parent directory. ESM modules are loaded with a `file://` URL as their
  // resolved_path which may carry (a) redundant slashes (file:////<abs>) and
  // (b) a cache-busting `?v=<hash>` query (drpy-node's loadEsmWithHash). Passing
  // such a URL straight to jsrt_get_parent_directory() made `../` climb inside
  // the URL string and produced bogus paths like
  //   <cwd>/file:////<cwd>/spider/catLib/crypto-js.js
  // (Cat source alist.js: import "../../libs_drpy/drpyCustom.js"). Node resolves
  // relative imports against the URL's path component, so strip scheme/query.
  char* normalized_base = NULL;
  const char* effective_base = base_path;
  if (strncmp(base_path, "file://", 7) == 0) {
    const char* p = base_path + 7;
    // Collapse any leading redundant slashes (file:/// and file://// both -> /)
    while (*p == '/') p++;
    // Strip query/fragment: they belong to the URL, not the filesystem path.
    size_t path_len = 0;
    while (p[path_len] && p[path_len] != '?' && p[path_len] != '#') path_len++;
    normalized_base = (char*)malloc(path_len + 2);
    if (!normalized_base) return NULL;
    normalized_base[0] = '/';  // restore a single leading separator
    memcpy(normalized_base + 1, p, path_len);
    normalized_base[path_len + 1] = '\0';
    effective_base = normalized_base;
    MODULE_DEBUG_RESOLVER("Normalized file:// base '%s' -> '%s'", base_path, effective_base);
  }

  char* base_dir = jsrt_get_parent_directory(effective_base);
  free(normalized_base);
  if (!base_dir)
    return NULL;

  // Special case: specifier is exactly "."
  if (strcmp(relative_path, ".") == 0) {
    MODULE_DEBUG_RESOLVER("Special case '.' resolved to parent directory: %s", base_dir);
    return base_dir;
  }

  // Handle ./ and ../ prefixes
  const char* clean_relative = relative_path;
  char* current_base = base_dir;
  int depth = 0;

  // Skip leading "./" or "../" sequences with depth limit
  while (clean_relative[0] == '.') {
    if (jsrt_is_path_separator(clean_relative[1])) {
      // Skip "./"
      clean_relative += 2;
      MODULE_DEBUG_RESOLVER("Skipped './' prefix, now at '%s'", clean_relative);
    } else if (clean_relative[1] == '.' && jsrt_is_path_separator(clean_relative[2])) {
      // Handle "../" - go up one level
      if (++depth > 100) {  // MAX_PATH_DEPTH
        MODULE_DEBUG_RESOLVER("Path depth exceeded: %d", depth);
        free(current_base);
        return NULL;
      }

      char* parent_dir = jsrt_get_parent_directory(current_base);
      free(current_base);
      if (!parent_dir)
        return NULL;
      current_base = parent_dir;
      clean_relative += 3;
      MODULE_DEBUG_RESOLVER("Handled '../' prefix, base now '%s', path now '%s'", current_base, clean_relative);
    } else {
      // Not a relative path prefix
      break;
    }
  }

  // Check if clean_relative is empty after processing prefixes
  if (clean_relative[0] == '\0') {
    MODULE_DEBUG_RESOLVER("Resolved to base directory (empty remaining path): %s", current_base);
    return current_base;
  }

  // Special case: specifier is exactly ".." (no trailing separator). The while
  // loop above only strips "./" and "../" with a trailing separator, so a bare
  // ".." would be joined as a literal filename (e.g. ajv's require("..")).
  if (strcmp(clean_relative, "..") == 0) {
    char* parent = jsrt_get_parent_directory(current_base);
    free(current_base);
    MODULE_DEBUG_RESOLVER("Bare '..' resolved to parent: %s", parent);
    return parent;
  }

  // Join the cleaned relative path with the final base directory
  char* result = jsrt_path_join(current_base, clean_relative);
  free(current_base);

  MODULE_DEBUG_RESOLVER("Resolved to '%s'", result);
  return result;
}

// ==== Security Validation ====

bool jsrt_is_safe_path(const char* path) {
  if (!path) {
    return false;
  }

  // Check for null bytes
  if (strchr(path, '\0') != path + strlen(path)) {
    return false;
  }

  // Check for obvious path traversal patterns
  if (strstr(path, "../") != NULL || strstr(path, "..\\") != NULL) {
    return false;
  }

  // Check for patterns that might escape current directory
  if (strstr(path, "%2e%2e") != NULL || strstr(path, "%2E%2E") != NULL) {
    return false;  // URL encoded "../"
  }

  // Check for absolute paths that might access system directories
  if (jsrt_is_absolute_path(path)) {
    // On Unix, check for dangerous system paths
    if (strncmp(path, "/etc/", 5) == 0 || strncmp(path, "/bin/", 5) == 0 || strncmp(path, "/sbin/", 6) == 0 ||
        strncmp(path, "/usr/", 5) == 0 || strncmp(path, "/var/", 5) == 0 || strncmp(path, "/sys/", 5) == 0 ||
        strncmp(path, "/proc/", 6) == 0) {
      return false;
    }

    // On Windows, check for dangerous system paths
    if (strncasecmp(path, "C:\\Windows\\", 12) == 0 || strncasecmp(path, "C:\\Program Files\\", 17) == 0 ||
        strncasecmp(path, "C:\\ProgramData\\", 15) == 0) {
      return false;
    }
  }

  // Check for extremely long paths that might cause buffer overflows
  if (strlen(path) > 4096) {
    return false;
  }

  // Check for suspicious patterns
  if (strstr(path, "://") != NULL) {
    // Allow certain protocols but check for dangerous ones
    if (strncasecmp(path, "file://", 7) != 0 && strncasecmp(path, "http://", 7) != 0 &&
        strncasecmp(path, "https://", 8) != 0) {
      return false;
    }
  }

  return true;
}
