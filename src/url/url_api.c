#include "url.h"

// Class IDs
__thread JSClassID JSRT_URLClassID;
__thread JSClassID JSRT_URLSearchParamsClassID;
__thread JSClassID JSRT_URLSearchParamsIteratorClassID;

// Class definitions
static void JSRT_URLFinalize(JSRuntime* rt, JSValue val) {
  JSRT_URL* url = JS_GetOpaque(val, JSRT_URLClassID);
  if (url) {
    JSRT_FreeURL(url);
  }
}

static JSClassDef JSRT_URLClass = {
    .class_name = "URL",
    .finalizer = JSRT_URLFinalize,
};

// Helper function to validate UTF-8 sequence
static int is_valid_utf8_sequence(const unsigned char* bytes, size_t start, size_t max_len, size_t* seq_len) {
  if (start >= max_len)
    return 0;

  unsigned char c = bytes[start];

  if (c < 0x80) {
    // ASCII
    *seq_len = 1;
    return 1;
  } else if ((c & 0xE0) == 0xC0) {
    // 2-byte sequence
    if (start + 1 >= max_len)
      return 0;
    *seq_len = 2;
    return (bytes[start + 1] & 0xC0) == 0x80;
  } else if ((c & 0xF0) == 0xE0) {
    // 3-byte sequence
    if (start + 2 >= max_len)
      return 0;
    *seq_len = 3;
    return (bytes[start + 1] & 0xC0) == 0x80 && (bytes[start + 2] & 0xC0) == 0x80;
  } else if ((c & 0xF8) == 0xF0) {
    // 4-byte sequence
    if (start + 3 >= max_len)
      return 0;
    *seq_len = 4;
    return (bytes[start + 1] & 0xC0) == 0x80 && (bytes[start + 2] & 0xC0) == 0x80 && (bytes[start + 3] & 0xC0) == 0x80;
  }

  return 0;  // Invalid UTF-8 start byte
}

// Helper function to strip only specific control characters from URL strings
// According to WHATWG URL spec, only tab (0x09), LF (0x0A), and CR (0x0D) should be removed
// Other control characters (like null bytes) should be preserved for percent-encoding later
static char* JSRT_StripURLControlCharacters(const char* input, size_t input_len) {
  if (!input)
    return NULL;

  // First pass: find the range after stripping leading/trailing C0 controls and spaces
  // This mimics what strip_url_whitespace will do later
  size_t start = 0;
  size_t end = input_len;

  // Skip leading C0 controls and spaces
  while (start < end && (unsigned char)input[start] <= 0x20) {
    start++;
  }

  // Skip trailing C0 controls and spaces
  while (end > start && (unsigned char)input[end - 1] <= 0x20) {
    end--;
  }

  // Fast path: the overwhelmingly common case is a plain printable ASCII URL
  // (0x21..0x7E) with no tabs/newlines, no C0 controls and no UTF-8 sequences.
  // The full pass below would allocate input_len*3 bytes and copy byte by byte;
  // here a single scan plus one exact-size allocation suffices.
  {
    size_t i = 0;
    for (; i < input_len; i++) {
      unsigned char c = (unsigned char)input[i];
      if (c < 0x21 || c > 0x7E)
        break;
    }
    if (i == input_len) {
      char* out = malloc(input_len + 1);
      if (out) {
        memcpy(out, input, input_len);
        out[input_len] = '\0';
      }
      return out;
    }
  }

  // Calculate maximum possible length
  char* result = malloc(input_len * 3 + 1);
  if (!result)
    return NULL;

  size_t j = 0;
  for (size_t i = 0; i < input_len; i++) {
    unsigned char c = (unsigned char)input[i];

    // Per WHATWG URL spec: "Remove all ASCII tab or newline from input"
    // Remove tab (0x09), line feed (0x0A) and carriage return (0x0D)
    if (c == 0x09 || c == 0x0A || c == 0x0D) {
      continue;  // Skip tab, LF and CR characters completely
    }

    // Check if we're in the middle range (not leading/trailing)
    int in_middle = (i >= start && i < end);

    // For UTF-8 sequences, validate and copy them but don't reject based on specific characters
    // Many Unicode characters that were previously rejected should be allowed per WPT tests
    if (c >= 0x80) {
      size_t utf8_len;
      if (!is_valid_utf8_sequence((const unsigned char*)input, i, input_len, &utf8_len)) {
        // Only reject truly malformed UTF-8
        free(result);
        return NULL;
      }

      // Check for specific problematic Unicode characters that should cause URL parsing to fail
      if (utf8_len == 3 && i + 2 < input_len) {
        unsigned char c2 = (unsigned char)input[i + 1];
        unsigned char c3 = (unsigned char)input[i + 2];

        if (c == 0xE2 || c == 0xEF) {
          JSRT_Debug("preprocess_url_string: checking UTF-8 sequence: 0x%02X 0x%02X 0x%02X", c, c2, c3);
        }

        // Note: Unicode zero-width character stripping has been moved to hostname processing
        // to ensure context-sensitive handling per WHATWG URL specification.
        // These characters should only be stripped from authority/hostname parts, not from paths.
      }

      // Copy the entire valid UTF-8 sequence
      for (size_t k = 0; k < utf8_len && i + k < input_len; k++) {
        result[j++] = input[i + k];
      }
      i += utf8_len - 1;  // Skip the rest of the sequence (loop will increment i)
    } else {
      // ASCII character
      if (c < 0x20 && c != 0x09 && c != 0x0A && c != 0x0D) {
        // C0 control characters (0x00-0x08, 0x0B-0x1F): percent-encode them immediately
        // This includes null bytes (0x00) which must be percent-encoded to %00
        // Per WHATWG URL spec, C0 controls in paths/query/fragment should be percent-encoded
        // We percent-encode them here to avoid C string limitations (null terminator issues)
        if (in_middle) {
          // Percent-encode C0 controls in the middle of URL
          result[j++] = '%';
          result[j++] = "0123456789ABCDEF"[c >> 4];
          result[j++] = "0123456789ABCDEF"[c & 15];
        }
        // Skip leading/trailing C0 controls (they're stripped per WHATWG spec)
        continue;
      }
      // Copy other ASCII characters as-is
      result[j++] = c;
    }
  }
  result[j] = '\0';
  return result;
}

static JSValue JSRT_URLConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "URL constructor requires at least 1 argument");
  }

  size_t url_str_len;
  char* url_str_raw = JSRT_StringToUTF8WithSurrogateReplacement(ctx, argv[0], &url_str_len);
  if (!url_str_raw) {
    return JS_EXCEPTION;
  }

  // Per WHATWG URL specification, < and > characters should be percent-encoded, not rejected
  // They are valid in URLs and should be processed normally by the parser
  // Remove the overly restrictive character validation

  // Strip control characters as per URL specification
  char* url_str = JSRT_StripURLControlCharacters(url_str_raw, url_str_len);
  free(url_str_raw);
  if (!url_str) {
    return JS_ThrowTypeError(ctx, "Invalid URL");
  }

  char* base_str_raw = NULL;
  char* base_str = NULL;
  if (argc >= 2 && !JS_IsUndefined(argv[1])) {
    size_t base_str_len;
    base_str_raw = JSRT_StringToUTF8WithSurrogateReplacement(ctx, argv[1], &base_str_len);
    if (!base_str_raw) {
      free(url_str);
      return JS_EXCEPTION;
    }
    base_str = JSRT_StripURLControlCharacters(base_str_raw, base_str_len);
    free(base_str_raw);
    if (!base_str) {
      free(url_str);
      return JS_ThrowTypeError(ctx, "Invalid URL");
    }
  }

  JSRT_URL* url = JSRT_ParseURL(url_str, base_str);
  if (!url) {
    free(url_str);
    if (base_str) {
      free(base_str);
    }
    return JS_ThrowTypeError(ctx, "Invalid URL");
  }

  url->ctx = ctx;  // Set context for managing search_params

  JSValue obj = JS_NewObjectClass(ctx, JSRT_URLClassID);
  JS_SetOpaque(obj, url);

  free(url_str);
  if (base_str) {
    free(base_str);
  }

  return obj;
}

// URL.canParse(url[, base]) static method
// Returns true if the URL parses successfully, false otherwise (never throws on parse failure).
static JSValue JSRT_URLCanParse(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_NewBool(ctx, 0);
  }

  // Convert the url argument to a USVString (UTF-8 with surrogate replacement), mirroring the
  // constructor. If conversion itself fails (e.g. ToString throws or OOM), propagate the error.
  size_t url_str_len;
  char* url_str_raw = JSRT_StringToUTF8WithSurrogateReplacement(ctx, argv[0], &url_str_len);
  if (!url_str_raw) {
    return JS_EXCEPTION;
  }

  char* url_str = JSRT_StripURLControlCharacters(url_str_raw, url_str_len);
  free(url_str_raw);
  if (!url_str) {
    // Malformed URL string - treat as unparseable rather than throwing.
    return JS_NewBool(ctx, 0);
  }

  char* base_str_raw = NULL;
  char* base_str = NULL;
  if (argc >= 2 && !JS_IsUndefined(argv[1])) {
    size_t base_str_len;
    base_str_raw = JSRT_StringToUTF8WithSurrogateReplacement(ctx, argv[1], &base_str_len);
    if (!base_str_raw) {
      free(url_str);
      return JS_EXCEPTION;
    }
    base_str = JSRT_StripURLControlCharacters(base_str_raw, base_str_len);
    free(base_str_raw);
    if (!base_str) {
      free(url_str);
      return JS_NewBool(ctx, 0);
    }
  }

  // Attempt parsing directly at the C level so no JS exception is set on failure.
  JSRT_URL* url = JSRT_ParseURL(url_str, base_str);

  free(url_str);
  free(base_str);  // free(NULL) is a safe no-op

  if (url) {
    // Successfully parsed: free the temporary structure and return true.
    // A freshly parsed URL has ctx == NULL and search_params == JS_UNDEFINED, so
    // JSRT_FreeURL will not touch any JSValue here.
    JSRT_FreeURL(url);
    return JS_NewBool(ctx, 1);
  }

  return JS_NewBool(ctx, 0);
}

// Property getters
static JSValue JSRT_URLGetHref(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_URL* url = JS_GetOpaque2(ctx, this_val, JSRT_URLClassID);
  if (!url)
    return JS_EXCEPTION;
  return JS_NewString(ctx, url->href);
}

static JSValue JSRT_URLGetProtocol(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_URL* url = JS_GetOpaque2(ctx, this_val, JSRT_URLClassID);
  if (!url)
    return JS_EXCEPTION;
  return JS_NewString(ctx, url->protocol);
}

static JSValue JSRT_URLGetUsername(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_URL* url = JS_GetOpaque2(ctx, this_val, JSRT_URLClassID);
  if (!url)
    return JS_EXCEPTION;

  if (!url->username || strlen(url->username) == 0) {
    return JS_NewString(ctx, "");
  }

  // Username property should return percent-encoded value
  char* encoded_username = url_userinfo_encode_with_scheme_name(url->username, url->protocol);
  JSValue result = JS_NewString(ctx, encoded_username ? encoded_username : "");
  free(encoded_username);
  return result;
}

static JSValue JSRT_URLGetPassword(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_URL* url = JS_GetOpaque2(ctx, this_val, JSRT_URLClassID);
  if (!url)
    return JS_EXCEPTION;

  if (!url->password || strlen(url->password) == 0) {
    return JS_NewString(ctx, "");
  }

  // Password property should return percent-encoded value
  char* encoded_password = url_userinfo_encode_with_scheme_name(url->password, url->protocol);
  JSValue result = JS_NewString(ctx, encoded_password ? encoded_password : "");
  free(encoded_password);
  return result;
}

static JSValue JSRT_URLGetHost(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_URL* url = JS_GetOpaque2(ctx, this_val, JSRT_URLClassID);
  if (!url)
    return JS_EXCEPTION;

  // Build host with normalized port
  if (url->hostname && strlen(url->hostname) > 0) {
    char* normalized_port = normalize_port(url->port, url->protocol);
    if (normalized_port && strlen(normalized_port) > 0) {
      // Host includes port
      size_t host_len = strlen(url->hostname) + strlen(normalized_port) + 2;
      char* final_host = malloc(host_len);
      if (!final_host) {
        free(normalized_port);
        return JS_EXCEPTION;
      }
      snprintf(final_host, host_len, "%s:%s", url->hostname, normalized_port);
      JSValue result = JS_NewString(ctx, final_host);
      free(final_host);
      free(normalized_port);
      return result;
    } else {
      // Host without port (port 0 or default port)
      free(normalized_port);
      return JS_NewString(ctx, url->hostname);
    }
  }

  return JS_NewString(ctx, url->host ? url->host : "");
}

static JSValue JSRT_URLGetHostname(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_URL* url = JS_GetOpaque2(ctx, this_val, JSRT_URLClassID);
  if (!url)
    return JS_EXCEPTION;
  return JS_NewString(ctx, url->hostname);
}

static JSValue JSRT_URLGetPort(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_URL* url = JS_GetOpaque2(ctx, this_val, JSRT_URLClassID);
  if (!url)
    return JS_EXCEPTION;

  // Return normalized port (empty string for port 0 and default ports)
  char* normalized_port = normalize_port(url->port, url->protocol);
  if (!normalized_port)
    return JS_NewString(ctx, "");  // Return empty string for invalid ports

  JSValue result = JS_NewString(ctx, normalized_port);
  free(normalized_port);
  return result;
}

static JSValue JSRT_URLGetPathname(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_URL* url = JS_GetOpaque2(ctx, this_val, JSRT_URLClassID);
  if (!url)
    return JS_EXCEPTION;

  // Pathname is already stored in properly encoded form during URL parsing
  // Just return it as-is (no additional encoding needed)
  // The encoding was already applied in parse_path_query_fragment() based on scheme type
  return JS_NewString(ctx, url->pathname ? url->pathname : "");
}

static JSValue JSRT_URLGetSearch(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_URL* url = JS_GetOpaque2(ctx, this_val, JSRT_URLClassID);
  if (!url)
    return JS_EXCEPTION;

  // Per WPT spec: empty query ("?") should return empty string, not "?"
  if (url->search && strcmp(url->search, "?") == 0) {
    return JS_NewString(ctx, "");
  }

  // Return the search string as-is (already properly encoded during parsing)
  return JS_NewString(ctx, url->search ? url->search : "");
}

static JSValue JSRT_URLSetSearch(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_URL* url = JS_GetOpaque2(ctx, this_val, JSRT_URLClassID);
  if (!url)
    return JS_EXCEPTION;

  if (argc < 1)
    return JS_UNDEFINED;

  const char* new_search = JS_ToCString(ctx, argv[0]);
  if (!new_search)
    return JS_EXCEPTION;

  // Update the search string
  free(url->search);
  if (new_search[0] == '?') {
    url->search = strdup(new_search);
    if (!url->search) {
      JS_FreeCString(ctx, new_search);
      return JS_EXCEPTION;
    }
  } else {
    size_t len = strlen(new_search);
    url->search = malloc(len + 2);
    if (!url->search) {
      JS_FreeCString(ctx, new_search);
      return JS_EXCEPTION;
    }
    snprintf(url->search, len + 2, "?%s", new_search);
  }

  // Update cached URLSearchParams object if it exists
  if (!JS_IsUndefined(url->search_params)) {
    JSRT_URLSearchParams* cached_params = JS_GetOpaque2(ctx, url->search_params, JSRT_URLSearchParamsClassID);
    if (cached_params) {
      // Free existing parameters
      JSRT_URLSearchParam* param = cached_params->params;
      while (param) {
        JSRT_URLSearchParam* next = param->next;
        free(param->name);
        free(param->value);
        free(param);
        param = next;
      }

      // Parse new search string into existing URLSearchParams object
      JSRT_URLSearchParams* new_params = JSRT_ParseSearchParams(url->search, strlen(url->search));
      if (new_params) {
        cached_params->params = new_params->params;
        new_params->params = NULL;  // Prevent double free
        JSRT_FreeSearchParams(new_params);
      } else {
        cached_params->params = NULL;
      }
    }
  }

  // Rebuild href with new search component
  build_href(url);

  JS_FreeCString(ctx, new_search);
  return JS_UNDEFINED;
}

// ---- URL Property Setters ----
// Each setter follows the same safe pattern as JSRT_URLSetSearch:
// 1. Validate arguments
// 2. Check opaque_path where relevant
// 3. Free old field value, set new value
// 4. Call build_href() to rebuild the href string
// This avoids the complex reparse approach that could corrupt memory.

static JSValue JSRT_URLSetHref(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_URL* url = JS_GetOpaque2(ctx, this_val, JSRT_URLClassID);
  if (!url) return JS_EXCEPTION;
  if (argc < 1) return JS_UNDEFINED;

  const char* new_href = JS_ToCString(ctx, argv[0]);
  if (!new_href) return JS_EXCEPTION;

  // Parse the new URL
  JSRT_URL* new_url = JSRT_ParseURL(new_href, NULL);
  JS_FreeCString(ctx, new_href);
  if (!new_url) {
    return JS_ThrowTypeError(ctx, "Invalid URL");
  }

  // Preserve search_params and ctx
  JSValue saved_sp = url->search_params;
  JSContext* saved_ctx = url->ctx;
  new_url->search_params = saved_sp;
  new_url->ctx = saved_ctx;

  // Update cached searchParams if exists
  if (!JS_IsUndefined(saved_sp)) {
    JSRT_URLSearchParams* sp = JS_GetOpaque2(ctx, saved_sp, JSRT_URLSearchParamsClassID);
    if (sp) {
      JSRT_URLSearchParam* param = sp->params;
      while (param) { JSRT_URLSearchParam* next = param->next; free(param->name); free(param->value); free(param); param = next; }
      JSRT_URLSearchParams* new_sp = JSRT_ParseSearchParams(new_url->search, strlen(new_url->search));
      if (new_sp) { sp->params = new_sp->params; new_sp->params = NULL; JSRT_FreeSearchParams(new_sp); }
      else { sp->params = NULL; }
    }
  }

  // Swap all fields: free old, copy new
  free(url->href); url->href = new_url->href; new_url->href = NULL;
  free(url->protocol); url->protocol = new_url->protocol; new_url->protocol = NULL;
  free(url->username); url->username = new_url->username; new_url->username = NULL;
  free(url->password); url->password = new_url->password; new_url->password = NULL;
  free(url->host); url->host = new_url->host; new_url->host = NULL;
  free(url->hostname); url->hostname = new_url->hostname; new_url->hostname = NULL;
  free(url->port); url->port = new_url->port; new_url->port = NULL;
  free(url->pathname); url->pathname = new_url->pathname; new_url->pathname = NULL;
  free(url->search); url->search = new_url->search; new_url->search = NULL;
  free(url->hash); url->hash = new_url->hash; new_url->hash = NULL;
  free(url->origin); url->origin = new_url->origin; new_url->origin = NULL;
  url->has_password_field = new_url->has_password_field;
  url->double_colon_at_pattern = new_url->double_colon_at_pattern;
  url->opaque_path = new_url->opaque_path;
  url->has_authority_syntax = new_url->has_authority_syntax;

  JSRT_FreeURL(new_url);
  return JS_UNDEFINED;
}

static JSValue JSRT_URLSetProtocol(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_URL* url = JS_GetOpaque2(ctx, this_val, JSRT_URLClassID);
  if (!url) return JS_EXCEPTION;
  if (argc < 1) return JS_UNDEFINED;

  const char* new_proto = JS_ToCString(ctx, argv[0]);
  if (!new_proto) return JS_EXCEPTION;

  // Ensure protocol ends with ':'
  size_t len = strlen(new_proto);
  char* proto_str;
  if (len > 0 && new_proto[len - 1] == ':') {
    proto_str = strdup(new_proto);
  } else {
    proto_str = malloc(len + 2);
    if (proto_str) snprintf(proto_str, len + 2, "%s:", new_proto);
  }
  JS_FreeCString(ctx, new_proto);
  if (!proto_str) return JS_EXCEPTION;

  free(url->protocol);
  url->protocol = proto_str;
  build_href(url);
  return JS_UNDEFINED;
}

static JSValue JSRT_URLSetUsername(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_URL* url = JS_GetOpaque2(ctx, this_val, JSRT_URLClassID);
  if (!url) return JS_EXCEPTION;
  if (argc < 1) return JS_UNDEFINED;
  if (url->opaque_path) return JS_UNDEFINED;

  const char* new_user = JS_ToCString(ctx, argv[0]);
  if (!new_user) return JS_EXCEPTION;

  free(url->username);
  url->username = strdup(new_user);
  JS_FreeCString(ctx, new_user);
  build_href(url);
  return JS_UNDEFINED;
}

static JSValue JSRT_URLSetPassword(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_URL* url = JS_GetOpaque2(ctx, this_val, JSRT_URLClassID);
  if (!url) return JS_EXCEPTION;
  if (argc < 1) return JS_UNDEFINED;
  if (url->opaque_path) return JS_UNDEFINED;

  const char* new_pass = JS_ToCString(ctx, argv[0]);
  if (!new_pass) return JS_EXCEPTION;

  free(url->password);
  url->password = strdup(new_pass);
  url->has_password_field = 1;
  JS_FreeCString(ctx, new_pass);
  build_href(url);
  return JS_UNDEFINED;
}

static JSValue JSRT_URLSetHost(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_URL* url = JS_GetOpaque2(ctx, this_val, JSRT_URLClassID);
  if (!url) return JS_EXCEPTION;
  if (argc < 1) return JS_UNDEFINED;
  if (url->opaque_path) return JS_UNDEFINED;

  const char* new_host = JS_ToCString(ctx, argv[0]);
  if (!new_host) return JS_EXCEPTION;

  // Parse hostname and port from new_host
  // Handle IPv6: [::1]:8080
  const char* colon = NULL;
  if (new_host[0] == '[') {
    // IPv6: find closing bracket
    const char* bracket = strchr(new_host, ']');
    if (bracket) {
      colon = *(bracket + 1) == ':' ? bracket + 1 : NULL;
    }
  } else {
    colon = strrchr(new_host, ':');
  }

  if (colon) {
    size_t host_len = colon - new_host;
    char* new_hostname = malloc(host_len + 1);
    if (new_hostname) { memcpy(new_hostname, new_host, host_len); new_hostname[host_len] = '\0'; }
    char* new_port = strdup(colon + 1);
    free(url->hostname); url->hostname = new_hostname ? new_hostname : url->hostname;
    free(url->port); url->port = new_port;
  } else {
    free(url->hostname); url->hostname = strdup(new_host);
    free(url->port); url->port = strdup("");
  }

  // Update host field too
  free(url->host);
  url->host = strdup(new_host);
  JS_FreeCString(ctx, new_host);
  build_href(url);
  return JS_UNDEFINED;
}

static JSValue JSRT_URLSetHostname(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_URL* url = JS_GetOpaque2(ctx, this_val, JSRT_URLClassID);
  if (!url) return JS_EXCEPTION;
  if (argc < 1) return JS_UNDEFINED;
  if (url->opaque_path) return JS_UNDEFINED;

  const char* new_hostname = JS_ToCString(ctx, argv[0]);
  if (!new_hostname) return JS_EXCEPTION;

  free(url->hostname);
  url->hostname = strdup(new_hostname);
  JS_FreeCString(ctx, new_hostname);
  build_href(url);
  return JS_UNDEFINED;
}

static JSValue JSRT_URLSetPort(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_URL* url = JS_GetOpaque2(ctx, this_val, JSRT_URLClassID);
  if (!url) return JS_EXCEPTION;
  if (argc < 1) return JS_UNDEFINED;
  if (url->opaque_path) return JS_UNDEFINED;

  const char* new_port = JS_ToCString(ctx, argv[0]);
  if (!new_port) return JS_EXCEPTION;

  free(url->port);
  url->port = strdup(new_port);
  JS_FreeCString(ctx, new_port);
  build_href(url);
  return JS_UNDEFINED;
}

static JSValue JSRT_URLSetPathname(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_URL* url = JS_GetOpaque2(ctx, this_val, JSRT_URLClassID);
  if (!url) return JS_EXCEPTION;
  if (argc < 1) return JS_UNDEFINED;
  if (url->opaque_path) return JS_UNDEFINED;

  const char* new_path = JS_ToCString(ctx, argv[0]);
  if (!new_path) return JS_EXCEPTION;

  free(url->pathname);
  url->pathname = strdup(new_path);
  JS_FreeCString(ctx, new_path);
  build_href(url);
  return JS_UNDEFINED;
}

static JSValue JSRT_URLSetHash(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_URL* url = JS_GetOpaque2(ctx, this_val, JSRT_URLClassID);
  if (!url) return JS_EXCEPTION;
  if (argc < 1) return JS_UNDEFINED;

  const char* new_hash = JS_ToCString(ctx, argv[0]);
  if (!new_hash) return JS_EXCEPTION;

  free(url->hash);
  if (new_hash[0] == '#') {
    url->hash = strdup(new_hash);
  } else if (strlen(new_hash) > 0) {
    size_t len = strlen(new_hash);
    url->hash = malloc(len + 2);
    if (url->hash) snprintf(url->hash, len + 2, "#%s", new_hash);
  } else {
    url->hash = strdup("");
  }
  JS_FreeCString(ctx, new_hash);
  build_href(url);
  return JS_UNDEFINED;
}

// URL.parse(url[, base]) - returns URL object or null (no throw)
static JSValue JSRT_URLParse(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) return JS_NULL;
  JSValue result = JSRT_URLConstructor(ctx, JS_UNDEFINED, argc, argv);
  if (JS_IsException(result)) {
    JSValue exc = JS_GetException(ctx);
    JS_FreeValue(ctx, exc);
    return JS_NULL;
  }
  return result;
}

static JSValue JSRT_URLGetHash(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_URL* url = JS_GetOpaque2(ctx, this_val, JSRT_URLClassID);
  if (!url)
    return JS_EXCEPTION;

  // Handle NULL or empty hash
  if (!url->hash || strlen(url->hash) == 0) {
    return JS_NewString(ctx, "");
  }

  // Per WPT spec: empty fragment ("#") should return empty string, not "#"
  if (strcmp(url->hash, "#") == 0) {
    return JS_NewString(ctx, "");
  }

  // Return the percent-encoded hash as per URL specification
  // Use scheme-appropriate encoding for fragments
  int is_special = is_special_scheme(url->protocol);
  char* encoded_hash = is_special ? url_fragment_encode(url->hash) : url_fragment_encode_nonspecial(url->hash);
  if (!encoded_hash)
    return JS_NewString(ctx, "");  // Return empty string instead of exception

  JSValue result = JS_NewString(ctx, encoded_hash);
  free(encoded_hash);
  return result;
}

static JSValue JSRT_URLGetOrigin(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_URL* url = JS_GetOpaque2(ctx, this_val, JSRT_URLClassID);
  if (!url)
    return JS_EXCEPTION;
  return JS_NewString(ctx, url->origin);
}

static JSValue JSRT_URLGetSearchParams(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_URL* url = JS_GetOpaque2(ctx, this_val, JSRT_URLClassID);
  if (!url)
    return JS_EXCEPTION;

  // Create URLSearchParams object if not already cached
  if (JS_IsUndefined(url->search_params)) {
    JSValue search_params_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "URLSearchParams");
    JSValue search_value = JS_NewString(ctx, url->search);
    url->search_params = JS_CallConstructor(ctx, search_params_ctor, 1, &search_value);

    // Set parent_url reference for URL integration
    JSRT_URLSearchParams* search_params = JS_GetOpaque2(ctx, url->search_params, JSRT_URLSearchParamsClassID);
    if (search_params) {
      search_params->parent_url = url;
      search_params->ctx = ctx;
    }

    JS_FreeValue(ctx, search_params_ctor);
    JS_FreeValue(ctx, search_value);
  }

  return JS_DupValue(ctx, url->search_params);
}

static JSValue JSRT_URLToString(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  return JSRT_URLGetHref(ctx, this_val, argc, argv);
}

static JSValue JSRT_URLToJSON(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  return JSRT_URLGetHref(ctx, this_val, argc, argv);
}

// URLSearchParams Finalizer
static void JSRT_URLSearchParamsFinalize(JSRuntime* rt, JSValue val) {
  JSRT_URLSearchParams* search_params = JS_GetOpaque(val, JSRT_URLSearchParamsClassID);
  if (search_params) {
    JSRT_FreeSearchParams(search_params);
  }
}

static JSClassDef JSRT_URLSearchParamsClass = {
    .class_name = "URLSearchParams",
    .finalizer = JSRT_URLSearchParamsFinalize,
};

// URLSearchParams constructor
static JSValue JSRT_URLSearchParamsConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  JSRT_URLSearchParams* search_params;

  if (argc >= 1 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
    JSValue init = argv[0];

    // First check if this is a DOMException or DOMException.prototype (should throw due to branding checks)
    if (!JS_IsString(init)) {
      JSValue global = JS_GetGlobalObject(ctx);
      JSValue dom_exception = JS_GetPropertyStr(ctx, global, "DOMException");
      if (!JS_IsUndefined(dom_exception)) {
        JSValue dom_exception_proto = JS_GetPropertyStr(ctx, dom_exception, "prototype");
        if (JS_SameValue(ctx, init, dom_exception_proto)) {
          // Only DOMException.prototype should throw, not DOMException itself
          JS_FreeValue(ctx, dom_exception_proto);
          JS_FreeValue(ctx, dom_exception);
          JS_FreeValue(ctx, global);
          return JS_ThrowTypeError(ctx, "Invalid argument to URLSearchParams constructor");
        }
        JS_FreeValue(ctx, dom_exception_proto);
      }
      JS_FreeValue(ctx, dom_exception);
      JS_FreeValue(ctx, global);

      // Check if it's an array or has Symbol.iterator (sequence/iterable)
      // This check must come BEFORE type-specific checks to handle custom iterators
      global = JS_GetGlobalObject(ctx);
      JSValue symbol_obj = JS_GetPropertyStr(ctx, global, "Symbol");
      JSValue iterator_symbol = JS_GetPropertyStr(ctx, symbol_obj, "iterator");
      JS_FreeValue(ctx, symbol_obj);
      JS_FreeValue(ctx, global);

      bool is_array = JS_IsArray(ctx, init);
      bool has_iterator = false;

      if (!JS_IsUndefined(iterator_symbol)) {
        JSAtom iterator_atom = JS_ValueToAtom(ctx, iterator_symbol);
        has_iterator = JS_HasProperty(ctx, init, iterator_atom);
        JS_FreeAtom(ctx, iterator_atom);
      }
      JS_FreeValue(ctx, iterator_symbol);

      if (is_array || has_iterator) {
        // It's an array or iterable (including URLSearchParams with custom iterator) - use sequence parser
        search_params = JSRT_ParseSearchParamsFromSequence(ctx, init);
        if (!search_params) {
          // If an exception is already pending (e.g., TypeError for invalid pairs), return it
          if (JS_HasException(ctx)) {
            return JS_EXCEPTION;
          }
          return JS_ThrowTypeError(ctx, "Invalid sequence argument to URLSearchParams constructor");
        }
      }
      // Check if it's already a URLSearchParams object (without custom iterator)
      else if (JS_GetOpaque2(ctx, init, JSRT_URLSearchParamsClassID)) {
        JSRT_URLSearchParams* src = JS_GetOpaque2(ctx, init, JSRT_URLSearchParamsClassID);
        search_params = JSRT_CreateEmptySearchParams();
        if (!search_params) {
          return JS_EXCEPTION;
        }

        // Copy all parameters
        JSRT_URLSearchParam* param = src->params;
        while (param) {
          JSRT_AddSearchParam(search_params, param->name, param->value);
          param = param->next;
        }
      }
      // Check if it's a FormData object
      else if (JS_GetOpaque2(ctx, init, JSRT_FormDataClassID)) {
        search_params = JSRT_ParseSearchParamsFromFormData(ctx, init);
        if (!search_params) {
          return JS_ThrowTypeError(ctx, "Invalid FormData argument to URLSearchParams constructor");
        }
      } else {
        // Check if this is a plain object (record type)
        // Plain objects should be treated as records where each enumerable property
        // becomes a key-value pair in the URLSearchParams
        search_params = JSRT_ParseSearchParamsFromRecord(ctx, init);
        if (!search_params) {
          // If parsing as record failed, check if an exception is already pending
          if (JS_HasException(ctx)) {
            return JS_EXCEPTION;
          }
          return JS_ThrowTypeError(ctx, "value is not iterable");
        }
      }
    }
    // Otherwise, treat as string
    else {
      size_t init_len;
      const char* init_str = JS_ToCStringLen(ctx, &init_len, init);
      if (!init_str) {
        return JS_EXCEPTION;
      }
      search_params = JSRT_ParseSearchParams(init_str, init_len);
      JS_FreeCString(ctx, init_str);
      if (!search_params) {
        return JS_EXCEPTION;
      }
    }
  } else {
    search_params = JSRT_CreateEmptySearchParams();
    if (!search_params) {
      return JS_EXCEPTION;
    }
  }

  JSValue obj = JS_NewObjectClass(ctx, JSRT_URLSearchParamsClassID);
  JS_SetOpaque(obj, search_params);
  return obj;
}

// Setup function
void JSRT_RuntimeSetupStdURL(JSRT_Runtime* rt) {
  JSContext* ctx = rt->ctx;

  JSRT_Debug("JSRT_RuntimeSetupStdURL: initializing URL/URLSearchParams API");

  // Register URL class
  JS_NewClassID(&JSRT_URLClassID);
  JS_NewClass(rt->rt, JSRT_URLClassID, &JSRT_URLClass);

  JSValue url_proto = JS_NewObject(ctx);

  // Properties with getters and setters
  JSValue get_href = JS_NewCFunction(ctx, JSRT_URLGetHref, "get href", 0);
  JSValue set_href = JS_NewCFunction(ctx, JSRT_URLSetHref, "set href", 1);
  JSValue get_protocol = JS_NewCFunction(ctx, JSRT_URLGetProtocol, "get protocol", 0);
  JSValue set_protocol = JS_NewCFunction(ctx, JSRT_URLSetProtocol, "set protocol", 1);
  JSValue get_username = JS_NewCFunction(ctx, JSRT_URLGetUsername, "get username", 0);
  JSValue set_username = JS_NewCFunction(ctx, JSRT_URLSetUsername, "set username", 1);
  JSValue get_password = JS_NewCFunction(ctx, JSRT_URLGetPassword, "get password", 0);
  JSValue set_password = JS_NewCFunction(ctx, JSRT_URLSetPassword, "set password", 1);
  JSValue get_host = JS_NewCFunction(ctx, JSRT_URLGetHost, "get host", 0);
  JSValue set_host = JS_NewCFunction(ctx, JSRT_URLSetHost, "set host", 1);
  JSValue get_hostname = JS_NewCFunction(ctx, JSRT_URLGetHostname, "get hostname", 0);
  JSValue set_hostname = JS_NewCFunction(ctx, JSRT_URLSetHostname, "set hostname", 1);
  JSValue get_port = JS_NewCFunction(ctx, JSRT_URLGetPort, "get port", 0);
  JSValue set_port = JS_NewCFunction(ctx, JSRT_URLSetPort, "set port", 1);
  JSValue get_pathname = JS_NewCFunction(ctx, JSRT_URLGetPathname, "get pathname", 0);
  JSValue set_pathname = JS_NewCFunction(ctx, JSRT_URLSetPathname, "set pathname", 1);
  JSValue get_search = JS_NewCFunction(ctx, JSRT_URLGetSearch, "get search", 0);
  JSValue set_search = JS_NewCFunction(ctx, JSRT_URLSetSearch, "set search", 1);
  JSValue get_hash = JS_NewCFunction(ctx, JSRT_URLGetHash, "get hash", 0);
  JSValue set_hash = JS_NewCFunction(ctx, JSRT_URLSetHash, "set hash", 1);
  JSValue get_origin = JS_NewCFunction(ctx, JSRT_URLGetOrigin, "get origin", 0);
  JSValue get_search_params = JS_NewCFunction(ctx, JSRT_URLGetSearchParams, "get searchParams", 0);

  JSAtom href_atom = JS_NewAtom(ctx, "href");
  JSAtom protocol_atom = JS_NewAtom(ctx, "protocol");
  JSAtom username_atom = JS_NewAtom(ctx, "username");
  JSAtom password_atom = JS_NewAtom(ctx, "password");
  JSAtom host_atom = JS_NewAtom(ctx, "host");
  JSAtom hostname_atom = JS_NewAtom(ctx, "hostname");
  JSAtom port_atom = JS_NewAtom(ctx, "port");
  JSAtom pathname_atom = JS_NewAtom(ctx, "pathname");
  JSAtom search_atom = JS_NewAtom(ctx, "search");
  JSAtom hash_atom = JS_NewAtom(ctx, "hash");
  JSAtom origin_atom = JS_NewAtom(ctx, "origin");
  JSAtom search_params_atom = JS_NewAtom(ctx, "searchParams");

  JS_DefinePropertyGetSet(ctx, url_proto, href_atom, get_href, set_href, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
  JS_DefinePropertyGetSet(ctx, url_proto, protocol_atom, get_protocol, set_protocol, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
  JS_DefinePropertyGetSet(ctx, url_proto, username_atom, get_username, set_username, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
  JS_DefinePropertyGetSet(ctx, url_proto, password_atom, get_password, set_password, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
  JS_DefinePropertyGetSet(ctx, url_proto, host_atom, get_host, set_host, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
  JS_DefinePropertyGetSet(ctx, url_proto, hostname_atom, get_hostname, set_hostname, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
  JS_DefinePropertyGetSet(ctx, url_proto, port_atom, get_port, set_port, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
  JS_DefinePropertyGetSet(ctx, url_proto, pathname_atom, get_pathname, set_pathname, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
  JS_DefinePropertyGetSet(ctx, url_proto, search_atom, get_search, set_search, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
  JS_DefinePropertyGetSet(ctx, url_proto, hash_atom, get_hash, set_hash, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
  JS_DefinePropertyGetSet(ctx, url_proto, origin_atom, get_origin, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, url_proto, search_params_atom, get_search_params, JS_UNDEFINED, JS_PROP_CONFIGURABLE);

  JS_FreeAtom(ctx, href_atom);
  JS_FreeAtom(ctx, protocol_atom);
  JS_FreeAtom(ctx, username_atom);
  JS_FreeAtom(ctx, password_atom);
  JS_FreeAtom(ctx, host_atom);
  JS_FreeAtom(ctx, hostname_atom);
  JS_FreeAtom(ctx, port_atom);
  JS_FreeAtom(ctx, pathname_atom);
  JS_FreeAtom(ctx, search_atom);
  JS_FreeAtom(ctx, hash_atom);
  JS_FreeAtom(ctx, origin_atom);
  JS_FreeAtom(ctx, search_params_atom);

  // Methods
  JS_SetPropertyStr(ctx, url_proto, "toString", JS_NewCFunction(ctx, JSRT_URLToString, "toString", 0));
  JS_SetPropertyStr(ctx, url_proto, "toJSON", JS_NewCFunction(ctx, JSRT_URLToJSON, "toJSON", 0));

  JS_SetClassProto(ctx, JSRT_URLClassID, url_proto);

  JSValue url_ctor = JS_NewCFunction2(ctx, JSRT_URLConstructor, "URL", 2, JS_CFUNC_constructor, 0);

  // Set the constructor's prototype property
  JS_SetPropertyStr(ctx, url_ctor, "prototype", JS_DupValue(ctx, url_proto));

  // Set the prototype's constructor property
  JS_SetPropertyStr(ctx, url_proto, "constructor", JS_DupValue(ctx, url_ctor));

  // Static method: URL.canParse(url[, base])
  JS_SetPropertyStr(ctx, url_ctor, "canParse", JS_NewCFunction(ctx, JSRT_URLCanParse, "canParse", 2));

  // Static method: URL.parse(url[, base]) - returns URL or null
  JS_SetPropertyStr(ctx, url_ctor, "parse", JS_NewCFunction(ctx, JSRT_URLParse, "parse", 2));

  JS_SetPropertyStr(ctx, rt->global, "URL", url_ctor);

  // Symbol.toStringTag for URL prototype
  {
    JSValue global_obj = JS_GetGlobalObject(ctx);
    JSValue symbol_obj = JS_GetPropertyStr(ctx, global_obj, "Symbol");
    if (JS_IsObject(symbol_obj)) {
      JSValue tag = JS_GetPropertyStr(ctx, symbol_obj, "toStringTag");
      if (JS_IsSymbol(tag)) {
        JS_DefinePropertyValue(ctx, url_proto, JS_ValueToAtom(ctx, tag), JS_NewString(ctx, "URL"), JS_PROP_CONFIGURABLE);
      }
      JS_FreeValue(ctx, tag);
    }
    JS_FreeValue(ctx, symbol_obj);
    JS_FreeValue(ctx, global_obj);
    // Clear any pending exception
    JSValue exc = JS_GetException(ctx);
    JS_FreeValue(ctx, exc);
  }

  // Register URLSearchParams class
  JS_NewClassID(&JSRT_URLSearchParamsClassID);
  JS_NewClass(rt->rt, JSRT_URLSearchParamsClassID, &JSRT_URLSearchParamsClass);

  JSValue search_params_proto = JS_NewObject(ctx);
  JSRT_RegisterURLSearchParamsMethods(ctx, search_params_proto);
  JSRT_RegisterURLSearchParamsIterators(ctx, search_params_proto);

  JSValue search_params_ctor =
      JS_NewCFunction2(ctx, JSRT_URLSearchParamsConstructor, "URLSearchParams", 1, JS_CFUNC_constructor, 0);

  // Set the constructor's prototype property
  JS_SetPropertyStr(ctx, search_params_ctor, "prototype", JS_DupValue(ctx, search_params_proto));

  // Set the class prototype
  JS_SetClassProto(ctx, JSRT_URLSearchParamsClassID, search_params_proto);

  // Set the prototype's constructor property
  JS_SetPropertyStr(ctx, search_params_proto, "constructor", JS_DupValue(ctx, search_params_ctor));

  JS_SetPropertyStr(ctx, rt->global, "URLSearchParams", search_params_ctor);

  // Symbol.toStringTag for URLSearchParams prototype
  {
    JSValue global_obj = JS_GetGlobalObject(ctx);
    JSValue symbol_obj = JS_GetPropertyStr(ctx, global_obj, "Symbol");
    if (JS_IsObject(symbol_obj)) {
      JSValue tag = JS_GetPropertyStr(ctx, symbol_obj, "toStringTag");
      if (JS_IsSymbol(tag)) {
        JS_DefinePropertyValue(ctx, search_params_proto, JS_ValueToAtom(ctx, tag),
                               JS_NewString(ctx, "URLSearchParams"), JS_PROP_CONFIGURABLE);
      }
      JS_FreeValue(ctx, tag);
    }
    JS_FreeValue(ctx, symbol_obj);
    JS_FreeValue(ctx, global_obj);
    JSValue exc = JS_GetException(ctx);
    JS_FreeValue(ctx, exc);
  }

  JSRT_Debug("URL/URLSearchParams API setup completed");
}
