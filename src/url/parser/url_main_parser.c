#include <ctype.h>
#include <errno.h>
#include <string.h>
#include "../url.h"

// Detect URL scheme and return scheme and remainder
int detect_url_scheme(const char* url, char** scheme, char** remainder) {
  if (!url || !scheme || !remainder)
    return -1;

  *scheme = NULL;
  *remainder = NULL;

  JSRT_Debug("detect_url_scheme: url='%s'", url);

  // Check for scheme and handle special cases
  char* scheme_colon = strchr(url, ':');

  JSRT_Debug("detect_url_scheme: scheme_colon=%p", (void*)scheme_colon);

  // URL schemes must start with a letter (per RFC 3986)
  // Paths starting with / should never be treated as having a scheme
  if (scheme_colon && scheme_colon > url && url[0] != '/' &&
      ((url[0] >= 'a' && url[0] <= 'z') || (url[0] >= 'A' && url[0] <= 'Z'))) {
    size_t scheme_len = scheme_colon - url;
    *scheme = malloc(scheme_len + 1);
    if (!*scheme) {
      return -1;
    }
    strncpy(*scheme, url, scheme_len);
    (*scheme)[scheme_len] = '\0';
    *remainder = scheme_colon + 1;
    JSRT_Debug("detect_url_scheme: scheme='%s', remainder='%s'", *scheme, *remainder);
    return 0;
  }

  JSRT_Debug("detect_url_scheme: no scheme found");
  return -1;  // No scheme found
}

// Create and initialize a new URL structure
JSRT_URL* create_url_structure(void) {
  JSRT_URL* parsed = malloc(sizeof(JSRT_URL));
  if (!parsed)
    return NULL;

  memset(parsed, 0, sizeof(JSRT_URL));

  // Initialize with empty strings to prevent NULL dereference
  // Check each allocation and clean up on failure
  parsed->href = strdup("");
  if (!parsed->href)
    goto cleanup_and_fail;

  parsed->protocol = strdup("");
  if (!parsed->protocol)
    goto cleanup_and_fail;

  parsed->username = strdup("");
  if (!parsed->username)
    goto cleanup_and_fail;

  parsed->password = strdup("");
  if (!parsed->password)
    goto cleanup_and_fail;

  parsed->host = strdup("");
  if (!parsed->host)
    goto cleanup_and_fail;

  parsed->hostname = strdup("");
  if (!parsed->hostname)
    goto cleanup_and_fail;

  parsed->port = strdup("");
  if (!parsed->port)
    goto cleanup_and_fail;

  parsed->pathname = strdup("");
  if (!parsed->pathname)
    goto cleanup_and_fail;

  parsed->search = strdup("");
  if (!parsed->search)
    goto cleanup_and_fail;

  parsed->hash = strdup("");
  if (!parsed->hash)
    goto cleanup_and_fail;

  parsed->origin = strdup("");
  if (!parsed->origin)
    goto cleanup_and_fail;

  parsed->search_params = JS_UNDEFINED;
  parsed->ctx = NULL;
  parsed->has_password_field = 0;
  parsed->double_colon_at_pattern = 0;
  parsed->opaque_path = 0;
  parsed->has_authority_syntax = 0;

  return parsed;

cleanup_and_fail:
  // Free any already allocated strings
  JSRT_FreeURL(parsed);
  return NULL;
}

