/**
 * Data URI Protocol Handler Implementation
 *
 * Parses data: URIs as defined in RFC 2397.
 * Format: data:[<mediatype>][;base64],<data>
 */

#include "data_handler.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#ifdef __linux__
#include <strings.h>  // for strncasecmp
#endif

#include "../util/module_debug.h"
#include "protocol_registry.h"

/**
 * Base64 decoding table
 */
static const int b64_decode_table[256] = {
    ['A'] = 0,  ['B'] = 1,  ['C'] = 2,  ['D'] = 3,  ['E'] = 4,  ['F'] = 5,  ['G'] = 6,  ['H'] = 7,
    ['I'] = 8,  ['J'] = 9,  ['K'] = 10, ['L'] = 11, ['M'] = 12, ['N'] = 13, ['O'] = 14, ['P'] = 15,
    ['Q'] = 16, ['R'] = 17, ['S'] = 18, ['T'] = 19, ['U'] = 20, ['V'] = 21, ['W'] = 22, ['X'] = 23,
    ['Y'] = 24, ['Z'] = 25,
    ['a'] = 26, ['b'] = 27, ['c'] = 28, ['d'] = 29, ['e'] = 30, ['f'] = 31, ['g'] = 32, ['h'] = 33,
    ['i'] = 34, ['j'] = 35, ['k'] = 36, ['l'] = 37, ['m'] = 38, ['n'] = 39, ['o'] = 40, ['p'] = 41,
    ['q'] = 42, ['r'] = 43, ['s'] = 44, ['t'] = 45, ['u'] = 46, ['v'] = 47, ['w'] = 48, ['x'] = 49,
    ['y'] = 50, ['z'] = 51,
    ['0'] = 52, ['1'] = 53, ['2'] = 54, ['3'] = 55, ['4'] = 56, ['5'] = 57, ['6'] = 58, ['7'] = 59,
    ['8'] = 60, ['9'] = 61,
    ['+'] = 62, ['/'] = 63,
};

/**
 * Decode base64 string
 *
 * Returns allocated buffer with decoded data and sets out_len.
 * Caller must free the returned buffer.
 */
static char* base64_decode(const char* input, size_t input_len, size_t* out_len) {
  if (!input || input_len == 0) {
    *out_len = 0;
    return NULL;
  }

  // Allocate output buffer (max 3/4 of input size + 1 for null terminator)
  size_t max_out = (input_len / 4) * 3 + 3;
  char* output = malloc(max_out);
  if (!output) {
    return NULL;
  }

  size_t out_pos = 0;
  size_t i = 0;

  while (i < input_len) {
    int b[4] = {0};
    int padding = 0;

    for (int j = 0; j < 4; j++) {
      while (i < input_len && (input[i] == ' ' || input[i] == '\n' || input[i] == '\r' || input[i] == '\t')) {
        i++;
      }
      if (i >= input_len) {
        break;
      }
      char c = input[i++];
      if (c == '=') {
        padding++;
        b[j] = 0;
      } else if (c == '+' || c == '/' || isalnum(c)) {
        b[j] = b64_decode_table[(unsigned char)c];
      } else {
        // Invalid character
        free(output);
        *out_len = 0;
        return NULL;
      }
    }

    if (padding > 2) {
      free(output);
      *out_len = 0;
      return NULL;
    }

    // Decode 4 base64 chars to 3 bytes
    output[out_pos++] = (char)((b[0] << 2) | (b[1] >> 4));
    if (padding < 2) {
      output[out_pos++] = (char)((b[1] << 4) | (b[2] >> 2));
    }
    if (padding < 1) {
      output[out_pos++] = (char)((b[2] << 6) | b[3]);
    }
  }

  *out_len = out_pos;
  // Null-terminate the output buffer for safety (some consumers expect
  // null-terminated strings even when a length is provided)
  output[out_pos] = '\0';
  return output;
}

/**
 * URL decode a string
 *
 * Returns allocated buffer with decoded data and sets out_len.
 * Caller must free the returned buffer.
 */
static char* url_decode_str(const char* input, size_t input_len, size_t* out_len) {
  if (!input || input_len == 0) {
    *out_len = 0;
    return NULL;
  }

  char* output = malloc(input_len + 1);
  if (!output) {
    return NULL;
  }

  size_t out_pos = 0;
  for (size_t i = 0; i < input_len; i++) {
    if (input[i] == '%' && i + 2 < input_len) {
      char hex[3] = {input[i + 1], input[i + 2], '\0'};
      char* endptr = NULL;
      long val = strtol(hex, &endptr, 16);
      if (endptr == hex + 2) {
        output[out_pos++] = (char)val;
        i += 2;
      } else {
        output[out_pos++] = input[i];
      }
    } else {
      output[out_pos++] = input[i];
    }
  }

  *out_len = out_pos;
  output[out_pos] = '\0';
  return output;
}

/**
 * Parse data: URI
 *
 * Format: data:[<mediatype>][;base64],<data>
 *
 * Returns allocated buffer with decoded content and sets out_len.
 * Caller must free the returned buffer.
 */
static char* parse_data_uri(const char* url, size_t* out_len) {
  if (!url || !out_len) {
    return NULL;
  }

  // Check for data: prefix (case-insensitive)
  if (strncasecmp(url, "data:", 5) != 0) {
    MODULE_DEBUG_ERROR("Invalid data URI (missing data: prefix): %s", url);
    return NULL;
  }

  const char* cursor = url + 5;  // Skip "data:"
  const char* url_end = url + strlen(url);

  // Find the comma that separates metadata from data
  const char* comma = strchr(cursor, ',');
  if (!comma) {
    MODULE_DEBUG_ERROR("Invalid data URI (missing comma): %s", url);
    return NULL;
  }

  // Parse metadata (between "data:" and ",")
  size_t meta_len = comma - cursor;
  bool is_base64 = false;

  // Check for ;base64 in metadata
  if (meta_len > 7) {
    // Look for ";base64" in the metadata
    const char* meta_end = cursor + meta_len;
    const char* search = cursor;
    while (search < meta_end) {
      const char* semicolon = memchr(search, ';', meta_end - search);
      if (!semicolon) break;
      if (meta_end - semicolon >= 7 && strncasecmp(semicolon, ";base64", 7) == 0) {
        is_base64 = true;
        break;
      }
      search = semicolon + 1;
    }
  }

  // Get data part (after comma)
  const char* data_start = comma + 1;
  size_t data_len = url_end - data_start;

  MODULE_DEBUG_PROTOCOL("Data URI: mediatype_len=%zu, is_base64=%s, data_len=%zu", meta_len,
                        is_base64 ? "true" : "false", data_len);

  if (data_len == 0) {
    *out_len = 0;
    char* empty = malloc(1);
    if (empty) empty[0] = '\0';
    return empty;
  }

  if (is_base64) {
    return base64_decode(data_start, data_len, out_len);
  } else {
    return url_decode_str(data_start, data_len, out_len);
  }
}

/**
 * Load function for data: URIs
 */
JSRT_ReadFileResult jsrt_data_handler_load(const char* url, void* user_data) {
  (void)user_data;  // Unused

  MODULE_DEBUG_PROTOCOL("Loading from data URI: %s", url);

  JSRT_ReadFileResult result = JSRT_ReadFileResultDefault();

  size_t content_len = 0;
  char* content = parse_data_uri(url, &content_len);
  if (!content) {
    result.error = JSRT_READ_FILE_ERROR_INVALID_DATA;
    MODULE_DEBUG_ERROR("Failed to parse data URI: %s", url);
    return result;
  }

  result.data = content;
  result.size = content_len;
  result.error = JSRT_READ_FILE_OK;

  MODULE_DEBUG_PROTOCOL("Successfully loaded data URI (%zu bytes)", content_len);
  return result;
}

/**
 * Initialize data URI protocol handler
 */
void jsrt_data_handler_init(void) {
  MODULE_DEBUG_PROTOCOL("Initializing data: protocol handler");

  JSRT_ProtocolHandler handler = {
      .protocol_name = "data", .load = jsrt_data_handler_load, .cleanup = NULL, .user_data = NULL};

  if (!jsrt_register_protocol_handler("data", &handler)) {
    MODULE_DEBUG_ERROR("Failed to register data: protocol handler");
    return;
  }

  MODULE_DEBUG_PROTOCOL("data: protocol handler registered successfully");
}

/**
 * Cleanup data URI protocol handler
 */
void jsrt_data_handler_cleanup(void) {
  MODULE_DEBUG_PROTOCOL("Cleaning up data: protocol handler");
  jsrt_unregister_protocol_handler("data");
}
