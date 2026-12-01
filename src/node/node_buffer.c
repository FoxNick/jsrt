#include <stdlib.h>
#include <string.h>
#include "../util/debug.h"
#include "node_modules.h"

// Forward declarations
static JSValue js_buffer_to_string(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

// Free callback for ArrayBuffers wrapping malloc'd Buffer data.
static void js_buffer_data_free(JSRuntime* rt, void* opaque, void* ptr) {
  (void)rt; (void)opaque;
  free(ptr);
}

// ---------------------------------------------------------------------------
// Encoding support (utf8, hex, base64, base64url, ascii, latin1/binary)
// ---------------------------------------------------------------------------

typedef enum {
  BUFFER_ENC_UTF8,
  BUFFER_ENC_HEX,
  BUFFER_ENC_BASE64,
  BUFFER_ENC_BASE64URL,
  BUFFER_ENC_ASCII,
  BUFFER_ENC_LATIN1,
  BUFFER_ENC_UNKNOWN
} buffer_encoding_t;

// Normalize an encoding name (case-insensitive). NULL or empty defaults to
// UTF-8. "utf-8" is treated as "utf8", "binary" as "latin1".
// Returns BUFFER_ENC_UNKNOWN for unrecognized encodings.
static buffer_encoding_t buffer_normalize_encoding(const char* enc) {
  if (enc == NULL || *enc == '\0') {
    return BUFFER_ENC_UTF8;
  }

  char buf[32];
  size_t i = 0;
  for (; enc[i] && i + 1 < sizeof(buf); i++) {
    char c = enc[i];
    if (c >= 'A' && c <= 'Z') {
      c = (char)(c + ('a' - 'A'));
    }
    buf[i] = c;
  }
  buf[i] = '\0';

  // If the input was truncated, it cannot match any known encoding.
  if (enc[i] != '\0') {
    return BUFFER_ENC_UNKNOWN;
  }

  if (strcmp(buf, "utf8") == 0 || strcmp(buf, "utf-8") == 0) {
    return BUFFER_ENC_UTF8;
  }
  if (strcmp(buf, "hex") == 0) {
    return BUFFER_ENC_HEX;
  }
  if (strcmp(buf, "base64") == 0) {
    return BUFFER_ENC_BASE64;
  }
  if (strcmp(buf, "base64url") == 0) {
    return BUFFER_ENC_BASE64URL;
  }
  if (strcmp(buf, "ascii") == 0) {
    return BUFFER_ENC_ASCII;
  }
  if (strcmp(buf, "latin1") == 0 || strcmp(buf, "binary") == 0) {
    return BUFFER_ENC_LATIN1;
  }
  return BUFFER_ENC_UNKNOWN;
}

// Returns the hex value of a single character, or -1 if not a hex digit.
static int buffer_hex_char_value(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Decode hex string `src` of length `len` into `dst`.
// Returns the number of bytes written, or (size_t)-1 on error (odd length or
// invalid hex digit). Caller must ensure `dst` has at least len/2 bytes.
static size_t buffer_hex_decode(uint8_t* dst, const char* src, size_t len) {
  if (len % 2 != 0) {
    return (size_t)-1;
  }
  size_t out = 0;
  for (size_t i = 0; i < len; i += 2) {
    int hi = buffer_hex_char_value(src[i]);
    int lo = buffer_hex_char_value(src[i + 1]);
    if (hi < 0 || lo < 0) {
      return (size_t)-1;
    }
    dst[out++] = (uint8_t)((hi << 4) | lo);
  }
  return out;
}

// Encode binary data `src` (length `len`) into `dst` as a lowercase hex string.
// `dst` must have at least 2*len+1 bytes. NUL-terminates the result.
static void buffer_hex_encode(char* dst, const uint8_t* src, size_t len) {
  static const char hex_digits[] = "0123456789abcdef";
  for (size_t i = 0; i < len; i++) {
    dst[i * 2] = hex_digits[(src[i] >> 4) & 0xF];
    dst[i * 2 + 1] = hex_digits[src[i] & 0xF];
  }
  dst[len * 2] = '\0';
}

// Standard base64 alphabet.
static const char kBase64Table[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

// Encode `data` (length `len`) as standard base64 with `=` padding.
// Returns a malloc'd NUL-terminated string, or NULL on OOM.
static char* buffer_base64_encode(const uint8_t* data, size_t len) {
  size_t output_len = 4 * ((len + 2) / 3);
  char* output = (char*)malloc(output_len + 1);
  if (!output) return NULL;

  size_t j = 0;
  for (size_t i = 0; i < len; i += 3) {
    uint32_t a = data[i];
    uint32_t b = i + 1 < len ? data[i + 1] : 0;
    uint32_t c = i + 2 < len ? data[i + 2] : 0;
    uint32_t triple = (a << 16) | (b << 8) | c;
    output[j++] = kBase64Table[(triple >> 18) & 63];
    output[j++] = kBase64Table[(triple >> 12) & 63];
    output[j++] = i + 1 < len ? kBase64Table[(triple >> 6) & 63] : '=';
    output[j++] = i + 2 < len ? kBase64Table[triple & 63] : '=';
  }
  output[output_len] = '\0';
  return output;
}

// Decode a single base64 character to its 6-bit value, or -1 if invalid.
static int buffer_base64_char_value(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

// Decode a standard base64 string into binary. Accepts optional `=` padding
// and ignores ASCII whitespace. `*out_len` receives the byte count.
// Returns a malloc'd buffer (caller frees) or NULL on error.
static uint8_t* buffer_base64_decode(const char* str, size_t* out_len) {
  size_t n = strlen(str);

  // Build a cleaned (whitespace-stripped) copy with room for added padding.
  char* clean = (char*)malloc(n + 4 + 1);
  if (!clean) return NULL;

  size_t cl = 0;
  int padding = 0;
  bool saw_pad = false;
  for (size_t i = 0; i < n; i++) {
    char c = str[i];
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
      continue;
    }
    if (c == '=') {
      saw_pad = true;
      padding++;
      clean[cl++] = c;
      continue;
    }
    if (saw_pad) {
      // Non-padding data after padding is invalid.
      free(clean);
      return NULL;
    }
    if (buffer_base64_char_value(c) < 0) {
      free(clean);
      return NULL;
    }
    clean[cl++] = c;
  }

  // Add padding if missing so length is a multiple of 4.
  if (padding == 0) {
    while (cl % 4 != 0) {
      clean[cl++] = '=';
      padding++;
    }
  }
  clean[cl] = '\0';

  if (cl == 0) {
    free(clean);
    uint8_t* out = (uint8_t*)malloc(1);
    if (out) {
      out[0] = 0;
      *out_len = 0;
    }
    return out;
  }

  if (cl % 4 != 0 || padding > 2) {
    free(clean);
    return NULL;
  }

  size_t num_groups = cl / 4;
  size_t max_out = num_groups * 3;
  uint8_t* out = (uint8_t*)malloc(max_out + 1);
  if (!out) {
    free(clean);
    return NULL;
  }

  size_t out_idx = 0;
  for (size_t i = 0; i < num_groups; i++) {
    int v0 = buffer_base64_char_value(clean[i * 4]);
    int v1 = buffer_base64_char_value(clean[i * 4 + 1]);
    char c2 = clean[i * 4 + 2];
    char c3 = clean[i * 4 + 3];
    if (v0 < 0 || v1 < 0) {
      free(out);
      free(clean);
      return NULL;
    }
    out[out_idx++] = (uint8_t)((v0 << 2) | ((v1 >> 4) & 0x3));
    if (c2 != '=') {
      int v2 = buffer_base64_char_value(c2);
      if (v2 < 0) {
        free(out);
        free(clean);
        return NULL;
      }
      out[out_idx++] = (uint8_t)(((v1 & 0xF) << 4) | ((v2 >> 2) & 0xF));
      if (c3 != '=') {
        int v3 = buffer_base64_char_value(c3);
        if (v3 < 0) {
          free(out);
          free(clean);
          return NULL;
        }
        out[out_idx++] = (uint8_t)(((v2 & 0x3) << 6) | (v3 & 0x3F));
      } else {
        // c3 must be '=' when c2 is not '=' but c3 is.
      }
    } else {
      // c2 == '=', c3 must also be '='.
      if (c3 != '=') {
        free(out);
        free(clean);
        return NULL;
      }
    }
  }

  free(clean);
  *out_len = out_idx;
  return out;
}

// Encode `data` (length `len`) as URL-safe base64 (base64url): uses '-' and
// '_' instead of '+' and '/', and strips '=' padding.
// Returns a malloc'd NUL-terminated string, or NULL on OOM.
static char* buffer_base64url_encode(const uint8_t* data, size_t len) {
  char* encoded = buffer_base64_encode(data, len);
  if (!encoded) return NULL;

  // Translate + -> -, / -> _, and strip '=' padding (in place).
  size_t out = 0;
  for (size_t i = 0; encoded[i] != '\0'; i++) {
    char c = encoded[i];
    if (c == '+') {
      encoded[out++] = '-';
    } else if (c == '/') {
      encoded[out++] = '_';
    } else if (c == '=') {
      break;  // stop at first padding char
    } else {
      encoded[out++] = c;
    }
  }
  encoded[out] = '\0';
  return encoded;
}

// Decode a base64url string into binary. Translates '-'->'+' and '_'->'/',
// adds missing padding, then decodes as standard base64.
// Returns a malloc'd buffer (caller frees) or NULL on error.
static uint8_t* buffer_base64url_decode(const char* str, size_t* out_len) {
  size_t n = strlen(str);
  char* translated = (char*)malloc(n + 4 + 1);
  if (!translated) return NULL;

  size_t tl = 0;
  for (size_t i = 0; i < n; i++) {
    char c = str[i];
    if (c == '-') c = '+';
    else if (c == '_') c = '/';
    translated[tl++] = c;
  }
  translated[tl] = '\0';

  uint8_t* result = buffer_base64_decode(translated, out_len);
  free(translated);
  return result;
}

// Decode the UTF-8 byte sequence `src` (length `len`) into one byte per Unicode
// code point, masking each code point with `mask` (0x7F for ASCII, 0xFF for
// Latin-1). `dst` must have space for at least `len` bytes (worst case every
// input byte is a single-code-point ASCII byte). Returns the number of bytes
// written. Invalid/truncated UTF-8 sequences are treated as single bytes.
static size_t buffer_utf8_to_single_byte(uint8_t* dst, const char* src, size_t len, uint32_t mask) {
  size_t out = 0;
  size_t i = 0;
  while (i < len) {
    uint32_t cp;
    uint8_t b = (uint8_t)src[i];
    size_t adv;
    if (b < 0x80) {
      cp = b;
      adv = 1;
    } else if ((b & 0xE0) == 0xC0 && i + 1 < len) {
      cp = ((uint32_t)(b & 0x1F) << 6) | ((uint8_t)src[i + 1] & 0x3F);
      adv = 2;
    } else if ((b & 0xF0) == 0xE0 && i + 2 < len) {
      cp = ((uint32_t)(b & 0x0F) << 12) | ((uint32_t)((uint8_t)src[i + 1] & 0x3F) << 6) |
           ((uint8_t)src[i + 2] & 0x3F);
      adv = 3;
    } else if ((b & 0xF8) == 0xF0 && i + 3 < len) {
      cp = ((uint32_t)(b & 0x07) << 18) | ((uint32_t)((uint8_t)src[i + 1] & 0x3F) << 12) |
           ((uint32_t)((uint8_t)src[i + 2] & 0x3F) << 6) | ((uint8_t)src[i + 3] & 0x3F);
      adv = 4;
    } else {
      // Invalid or truncated leading byte: treat as a single byte.
      cp = b;
      adv = 1;
    }
    dst[out++] = (uint8_t)(cp & mask);
    i += adv;
  }
  return out;
}

// Count the number of Unicode code points in a UTF-8 byte sequence of length
// `len`. Used to compute byte lengths for ascii/latin1 encodings.
static size_t buffer_utf8_codepoint_count(const char* src, size_t len) {
  size_t count = 0;
  size_t i = 0;
  while (i < len) {
    uint8_t b = (uint8_t)src[i];
    size_t adv;
    if (b < 0x80) {
      adv = 1;
    } else if ((b & 0xE0) == 0xC0) {
      adv = 2;
    } else if ((b & 0xF0) == 0xE0) {
      adv = 3;
    } else if ((b & 0xF8) == 0xF0) {
      adv = 4;
    } else {
      adv = 1;
    }
    if (i + adv > len) {
      adv = 1;
    }
    count++;
    i += adv;
  }
  return count;
}

// Build a JS string from Latin-1 byte data, expanding each byte to its proper
// UTF-8 representation (bytes 0x80..0xFF become two-byte UTF-8 sequences).
static JSValue js_new_string_from_latin1(JSContext* ctx, const uint8_t* data, size_t len) {
  size_t utf8_len = len;
  for (size_t i = 0; i < len; i++) {
    if (data[i] >= 0x80) utf8_len++;
  }
  char* buf = (char*)malloc(utf8_len + 1);
  if (!buf) return JS_ThrowOutOfMemory(ctx);

  size_t j = 0;
  for (size_t i = 0; i < len; i++) {
    uint8_t b = data[i];
    if (b < 0x80) {
      buf[j++] = (char)b;
    } else {
      buf[j++] = (char)(0xC0 | (b >> 6));
      buf[j++] = (char)(0x80 | (b & 0x3F));
    }
  }
  buf[j] = '\0';
  JSValue result = JS_NewStringLen(ctx, buf, j);
  free(buf);
  return result;
}

// Build a JS string from ASCII byte data (each byte masked to 7 bits).
static JSValue js_new_string_from_ascii(JSContext* ctx, const uint8_t* data, size_t len) {
  char* buf = (char*)malloc(len + 1);
  if (!buf) return JS_ThrowOutOfMemory(ctx);
  for (size_t i = 0; i < len; i++) {
    buf[i] = (char)(data[i] & 0x7F);
  }
  buf[len] = '\0';
  JSValue result = JS_NewStringLen(ctx, buf, len);
  free(buf);
  return result;
}

// Helper to get buffer data from JSValue
static uint8_t* get_buffer_data(JSContext* ctx, JSValue obj, size_t* size) {
  size_t byte_offset;
  JSValue array_buffer = JS_GetTypedArrayBuffer(ctx, obj, &byte_offset, size, NULL);
  if (JS_IsException(array_buffer)) {
    return NULL;
  }

  size_t buffer_size;
  uint8_t* buffer = JS_GetArrayBuffer(ctx, &buffer_size, array_buffer);
  JS_FreeValue(ctx, array_buffer);

  if (!buffer) {
    return NULL;
  }

  return buffer + byte_offset;
}

// Helper to create Uint8Array from ArrayBuffer with Buffer methods
static JSValue create_uint8_array(JSContext* ctx, JSValue array_buffer) {
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue uint8_array_ctor = JS_GetPropertyStr(ctx, global, "Uint8Array");
  JSValue uint8_array = JS_CallConstructor(ctx, uint8_array_ctor, 1, &array_buffer);

  // Add Buffer-specific methods to the Uint8Array instance
  if (!JS_IsException(uint8_array)) {
    // Add toString method that converts bytes to string with encoding support
    JSValue toString_func = JS_NewCFunction(ctx, js_buffer_to_string, "toString", 3);
    JS_SetPropertyStr(ctx, uint8_array, "toString", toString_func);

    // Add a special marker to identify this as a Buffer
    JS_SetPropertyStr(ctx, uint8_array, "_isBuffer", JS_TRUE);
  }

  JS_FreeValue(ctx, uint8_array_ctor);
  JS_FreeValue(ctx, global);
  return uint8_array;
}

// Buffer.prototype.toString([encoding[, start[, end]]])
static JSValue js_buffer_to_string(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Get buffer data
  size_t buffer_size;
  uint8_t* buffer_data = get_buffer_data(ctx, this_val, &buffer_size);

  if (!buffer_data) {
    return JS_ThrowTypeError(ctx, "Invalid buffer object");
  }

  // Determine encoding (default: utf8).
  buffer_encoding_t enc = BUFFER_ENC_UTF8;
  if (argc > 0 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
    if (JS_IsString(argv[0])) {
      const char* enc_str = JS_ToCString(ctx, argv[0]);
      if (!enc_str) {
        return JS_EXCEPTION;
      }
      enc = buffer_normalize_encoding(enc_str);
      if (enc == BUFFER_ENC_UNKNOWN) {
        JS_ThrowTypeError(ctx, "Unknown encoding: %s", enc_str);
        JS_FreeCString(ctx, enc_str);
        return JS_EXCEPTION;
      }
      JS_FreeCString(ctx, enc_str);
    } else {
      return JS_ThrowTypeError(ctx, "The \"encoding\" argument must be of type string");
    }
  }

  // Determine start offset (default: 0).
  size_t start = 0;
  if (argc > 1 && !JS_IsUndefined(argv[1])) {
    int32_t s;
    if (JS_ToInt32(ctx, &s, argv[1]) < 0) {
      return JS_EXCEPTION;
    }
    if (s < 0) s = 0;
    if ((size_t)s > buffer_size) s = (int32_t)buffer_size;
    start = (size_t)s;
  }

  // Determine end offset (default: buffer_size).
  size_t end = buffer_size;
  if (argc > 2 && !JS_IsUndefined(argv[2])) {
    int32_t e;
    if (JS_ToInt32(ctx, &e, argv[2]) < 0) {
      return JS_EXCEPTION;
    }
    if (e < 0) e = 0;
    if ((size_t)e > buffer_size) e = (int32_t)buffer_size;
    end = (size_t)e;
  }

  if (start > end) {
    start = end;
  }
  size_t len = end - start;
  const uint8_t* data = buffer_data + start;

  switch (enc) {
    case BUFFER_ENC_UTF8:
      return JS_NewStringLen(ctx, (const char*)data, len);
    case BUFFER_ENC_ASCII:
      return js_new_string_from_ascii(ctx, data, len);
    case BUFFER_ENC_LATIN1:
      return js_new_string_from_latin1(ctx, data, len);
    case BUFFER_ENC_HEX: {
      if (len == 0) {
        return JS_NewString(ctx, "");
      }
      char* tmp = (char*)malloc(len * 2 + 1);
      if (!tmp) return JS_ThrowOutOfMemory(ctx);
      buffer_hex_encode(tmp, data, len);
      JSValue result = JS_NewString(ctx, tmp);
      free(tmp);
      return result;
    }
    case BUFFER_ENC_BASE64: {
      char* tmp = buffer_base64_encode(data, len);
      if (!tmp) return JS_ThrowOutOfMemory(ctx);
      JSValue result = JS_NewString(ctx, tmp);
      free(tmp);
      return result;
    }
    case BUFFER_ENC_BASE64URL: {
      char* tmp = buffer_base64url_encode(data, len);
      if (!tmp) return JS_ThrowOutOfMemory(ctx);
      JSValue result = JS_NewString(ctx, tmp);
      free(tmp);
      return result;
    }
    default:
      return JS_ThrowTypeError(ctx, "Unknown encoding");
  }
}

// Buffer.alloc(size[, fill[, encoding]])
static JSValue js_buffer_alloc(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "Buffer.alloc() requires at least 1 argument");
  }

  int32_t size;
  if (JS_ToInt32(ctx, &size, argv[0]) < 0) {
    return JS_EXCEPTION;
  }

  if (size < 0) {
    return JS_ThrowRangeError(ctx, "Invalid buffer size");
  }

  // Create ArrayBuffer with zeros
  uint8_t* data = malloc(size);
  if (size > 0 && !data) {
    return JS_ThrowOutOfMemory(ctx);
  }
  memset(data, 0, size);

  JSValue buffer = JS_NewArrayBuffer(ctx, data, size, js_buffer_data_free, NULL, false);
  if (JS_IsException(buffer)) {
    free(data);
    return JS_EXCEPTION;
  }

  JSValue uint8_array = create_uint8_array(ctx, buffer);
  JS_FreeValue(ctx, buffer);

  // Fill buffer if fill value provided
  if (argc > 1 && !JS_IsUndefined(argv[1])) {
    size_t buf_size;
    uint8_t* buf_data = get_buffer_data(ctx, uint8_array, &buf_size);

    if (buf_data && buf_size > 0) {
      if (JS_IsString(argv[1])) {
        const char* fill_str = JS_ToCString(ctx, argv[1]);
        if (fill_str) {
          size_t fill_len = strlen(fill_str);
          if (fill_len > 0) {
            for (size_t i = 0; i < buf_size; i++) {
              buf_data[i] = fill_str[i % fill_len];
            }
          }
          JS_FreeCString(ctx, fill_str);
        }
      } else {
        int32_t fill_val;
        if (JS_ToInt32(ctx, &fill_val, argv[1]) >= 0) {
          memset(buf_data, fill_val & 0xFF, buf_size);
        }
      }
    }
  }

  return uint8_array;
}

// Buffer.allocUnsafe(size)
static JSValue js_buffer_alloc_unsafe(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "Buffer.allocUnsafe() requires 1 argument");
  }

  int32_t size;
  if (JS_ToInt32(ctx, &size, argv[0]) < 0) {
    return JS_EXCEPTION;
  }

  if (size < 0) {
    return JS_ThrowRangeError(ctx, "Invalid buffer size");
  }

  // Create ArrayBuffer without initializing memory
  uint8_t* data = malloc(size);
  if (size > 0 && !data) {
    return JS_ThrowOutOfMemory(ctx);
  }

  JSValue buffer = JS_NewArrayBuffer(ctx, data, size, js_buffer_data_free, NULL, false);
  if (JS_IsException(buffer)) {
    free(data);
    return JS_EXCEPTION;
  }

  JSValue uint8_array = create_uint8_array(ctx, buffer);
  JS_FreeValue(ctx, buffer);

  return uint8_array;
}

// Buffer.from(array)
// Buffer.from(string[, encoding])
static JSValue js_buffer_from(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "Buffer.from() requires at least 1 argument");
  }

  JSValue arg = argv[0];

  // Handle string input
  if (JS_IsString(arg)) {
    // Use JS_ToCStringLen to get the actual byte length, not strlen.
    // strlen stops at the first \0 byte, truncating strings that contain
    // embedded null characters (valid in JSON string values).
    size_t str_len;
    const char* str = JS_ToCStringLen(ctx, &str_len, arg);
    if (!str) {
      return JS_EXCEPTION;
    }

    // Determine encoding (second argument). Defaults to UTF-8.
    buffer_encoding_t enc = BUFFER_ENC_UTF8;
    if (argc > 1 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1])) {
      if (JS_IsString(argv[1])) {
        const char* enc_str = JS_ToCString(ctx, argv[1]);
        if (!enc_str) {
          JS_FreeCString(ctx, str);
          return JS_EXCEPTION;
        }
        enc = buffer_normalize_encoding(enc_str);
        if (enc == BUFFER_ENC_UNKNOWN) {
          JS_ThrowTypeError(ctx, "Unknown encoding: %s", enc_str);
          JS_FreeCString(ctx, enc_str);
          JS_FreeCString(ctx, str);
          return JS_EXCEPTION;
        }
        JS_FreeCString(ctx, enc_str);
      } else {
        JS_FreeCString(ctx, str);
        return JS_ThrowTypeError(ctx, "The \"encoding\" argument must be of type string");
      }
    }

    // Decode the string into raw bytes according to the encoding.
    // For UTF-8, `data` aliases `str` (no copy needed before the buffer copy).
    // For all other encodings, `data` is a freshly malloc'd buffer.
    uint8_t* data = NULL;
    size_t data_len = 0;
    bool data_owned = true;

    switch (enc) {
      case BUFFER_ENC_UTF8:
        data = (uint8_t*)str;
        data_len = str_len;
        data_owned = false;
        break;
      case BUFFER_ENC_ASCII: {
        data = (uint8_t*)malloc(str_len + 1);
        if (!data) {
          JS_FreeCString(ctx, str);
          return JS_ThrowOutOfMemory(ctx);
        }
        data_len = buffer_utf8_to_single_byte(data, str, str_len, 0x7F);
        break;
      }
      case BUFFER_ENC_LATIN1: {
        data = (uint8_t*)malloc(str_len + 1);
        if (!data) {
          JS_FreeCString(ctx, str);
          return JS_ThrowOutOfMemory(ctx);
        }
        data_len = buffer_utf8_to_single_byte(data, str, str_len, 0xFF);
        break;
      }
      case BUFFER_ENC_HEX: {
        data = (uint8_t*)malloc(str_len / 2 + 1);
        if (!data) {
          JS_FreeCString(ctx, str);
          return JS_ThrowOutOfMemory(ctx);
        }
        data_len = buffer_hex_decode(data, str, str_len);
        if (data_len == (size_t)-1) {
          free(data);
          JS_FreeCString(ctx, str);
          return JS_ThrowTypeError(ctx, "Invalid hex string");
        }
        break;
      }
      case BUFFER_ENC_BASE64: {
        size_t out_len = 0;
        data = buffer_base64_decode(str, &out_len);
        if (!data) {
          JS_FreeCString(ctx, str);
          return JS_ThrowTypeError(ctx, "Invalid base64 string");
        }
        data_len = out_len;
        break;
      }
      case BUFFER_ENC_BASE64URL: {
        size_t out_len = 0;
        data = buffer_base64url_decode(str, &out_len);
        if (!data) {
          JS_FreeCString(ctx, str);
          return JS_ThrowTypeError(ctx, "Invalid base64url string");
        }
        data_len = out_len;
        break;
      }
      default:
        JS_FreeCString(ctx, str);
        return JS_ThrowTypeError(ctx, "Unknown encoding");
    }

    JSValue buffer = JS_NewArrayBufferCopy(ctx, data, data_len);
    if (data_owned) {
      free(data);
    }
    JS_FreeCString(ctx, str);

    if (JS_IsException(buffer)) {
      return JS_EXCEPTION;
    }

    JSValue uint8_array = create_uint8_array(ctx, buffer);
    JS_FreeValue(ctx, buffer);
    return uint8_array;
  }

  // Handle array input
  if (JS_IsArray(ctx, arg)) {
    JSValue length_val = JS_GetPropertyStr(ctx, arg, "length");
    int32_t length;
    if (JS_ToInt32(ctx, &length, length_val) < 0) {
      JS_FreeValue(ctx, length_val);
      return JS_EXCEPTION;
    }
    JS_FreeValue(ctx, length_val);

    if (length < 0) {
      return JS_ThrowRangeError(ctx, "Invalid array length");
    }

    uint8_t* data = malloc(length);
    if (length > 0 && !data) {
      return JS_ThrowOutOfMemory(ctx);
    }

    for (int32_t i = 0; i < length; i++) {
      JSValue item = JS_GetPropertyUint32(ctx, arg, i);
      int32_t val;
      if (JS_ToInt32(ctx, &val, item) >= 0) {
        data[i] = val & 0xFF;
      } else {
        data[i] = 0;
      }
      JS_FreeValue(ctx, item);
    }

    JSValue buffer = JS_NewArrayBuffer(ctx, data, length, js_buffer_data_free, NULL, false);
    if (JS_IsException(buffer)) {
      free(data);
      return JS_EXCEPTION;
    }

    JSValue uint8_array = create_uint8_array(ctx, buffer);
    JS_FreeValue(ctx, buffer);
    return uint8_array;
  }

  // Handle Uint8Array or other TypedArray input
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue uint8_array_ctor = JS_GetPropertyStr(ctx, global, "Uint8Array");
  if (JS_IsInstanceOf(ctx, arg, uint8_array_ctor) > 0) {
    // It's already a Uint8Array, just return it as is (or duplicate it)
    JS_FreeValue(ctx, uint8_array_ctor);
    JS_FreeValue(ctx, global);
    return JS_DupValue(ctx, arg);
  }
  JS_FreeValue(ctx, uint8_array_ctor);
  JS_FreeValue(ctx, global);

  // Handle ArrayBuffer input
  JSValue global_obj = JS_GetGlobalObject(ctx);
  JSValue array_buffer_ctor = JS_GetPropertyStr(ctx, global_obj, "ArrayBuffer");
  if (JS_IsInstanceOf(ctx, arg, array_buffer_ctor) > 0) {
    JSValue uint8_array = create_uint8_array(ctx, JS_DupValue(ctx, arg));
    JS_FreeValue(ctx, array_buffer_ctor);
    JS_FreeValue(ctx, global_obj);
    return uint8_array;
  }
  JS_FreeValue(ctx, array_buffer_ctor);
  JS_FreeValue(ctx, global_obj);

  return JS_ThrowTypeError(ctx, "Buffer.from() argument must be a string, array, ArrayBuffer, or TypedArray");
}

// Buffer.prototype.indexOf(value[, byteOffset][, encoding])
// Supports: number, string, Buffer/Uint8Array
static JSValue js_buffer_index_of(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  size_t buf_size;
  uint8_t* buf_data = get_buffer_data(ctx, this_val, &buf_size);
  if (!buf_data) {
    return JS_ThrowTypeError(ctx, "Invalid buffer object");
  }

  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "indexOf requires at least 1 argument");
  }

  // Parse byteOffset (optional, default 0)
  size_t byte_offset = 0;
  int arg_idx = 1;
  if (argc > 1 && JS_IsNumber(argv[1])) {
    int32_t off;
    JS_ToInt32(ctx, &off, argv[1]);
    if (off < 0) off += buf_size;
    if (off < 0) off = 0;
    if ((size_t)off > buf_size) off = buf_size;
    byte_offset = off;
    arg_idx = 2;
  }

  // If value is a number, search for single byte
  if (JS_IsNumber(argv[0])) {
    int32_t val;
    JS_ToInt32(ctx, &val, argv[0]);
    uint8_t target = (uint8_t)(val & 0xFF);
    for (size_t i = byte_offset; i < buf_size; i++) {
      if (buf_data[i] == target) {
        return JS_NewInt32(ctx, (int32_t)i);
      }
    }
    return JS_NewInt32(ctx, -1);
  }

  // If value is a string, convert to UTF-8 bytes and search
  uint8_t* needle_data = NULL;
  size_t needle_len = 0;
  bool needle_allocated = false;

  if (JS_IsString(argv[0])) {
    // Determine encoding (default utf8)
    const char* encoding = "utf8";
    if (argc > arg_idx && JS_IsString(argv[arg_idx])) {
      encoding = JS_ToCString(ctx, argv[arg_idx]);
    }
    const char* str = JS_ToCString(ctx, argv[0]);
    if (!str) return JS_EXCEPTION;
    size_t str_len = strlen(str);

    if (strcmp(encoding, "utf8") == 0 || strcmp(encoding, "utf-8") == 0) {
      needle_data = (uint8_t*)str;
      needle_len = str_len;
      // Don't free str, we use it directly
    } else if (strcmp(encoding, "ascii") == 0 || strcmp(encoding, "latin1") == 0 || strcmp(encoding, "binary") == 0) {
      needle_data = (uint8_t*)str;
      needle_len = str_len;
    } else if (strcmp(encoding, "hex") == 0) {
      needle_len = str_len / 2;
      needle_data = malloc(needle_len + 1);
      if (needle_data) {
        for (size_t i = 0; i < needle_len; i++) {
          int hi, lo;
          hi = (str[i*2] >= 'a') ? (str[i*2] - 'a' + 10) : (str[i*2] >= 'A') ? (str[i*2] - 'A' + 10) : (str[i*2] - '0');
          lo = (str[i*2+1] >= 'a') ? (str[i*2+1] - 'a' + 10) : (str[i*2+1] >= 'A') ? (str[i*2+1] - 'A' + 10) : (str[i*2+1] - '0');
          needle_data[i] = (hi << 4) | lo;
        }
        needle_allocated = true;
      }
      JS_FreeCString(ctx, str);
    } else {
      // Default: use UTF-8
      needle_data = (uint8_t*)str;
      needle_len = str_len;
    }
    if (argc > arg_idx && JS_IsString(argv[arg_idx])) {
      JS_FreeCString(ctx, encoding);
    }
  } else {
    // Try as Buffer/Uint8Array
    size_t nsize;
    uint8_t* ndata = get_buffer_data(ctx, argv[0], &nsize);
    if (ndata) {
      needle_data = ndata;
      needle_len = nsize;
    } else {
      return JS_ThrowTypeError(ctx, "indexOf value must be a number, string, or Buffer");
    }
  }

  if (needle_len == 0) {
    if (needle_allocated) free(needle_data);
    else if (JS_IsString(argv[0])) JS_FreeCString(ctx, (const char*)needle_data);
    return JS_NewInt32(ctx, (int32_t)byte_offset);
  }

  // Search for needle in buffer starting at byte_offset
  for (size_t i = byte_offset; i + needle_len <= buf_size; i++) {
    if (memcmp(buf_data + i, needle_data, needle_len) == 0) {
      if (needle_allocated) free(needle_data);
      else if (JS_IsString(argv[0])) JS_FreeCString(ctx, (const char*)needle_data);
      return JS_NewInt32(ctx, (int32_t)i);
    }
  }

  if (needle_allocated) free(needle_data);
  else if (JS_IsString(argv[0])) JS_FreeCString(ctx, (const char*)needle_data);
  return JS_NewInt32(ctx, -1);
}

// Buffer.isBuffer(obj)
static JSValue js_buffer_is_buffer(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }

  // Check if it has the Buffer marker
  JSValue is_buffer_marker = JS_GetPropertyStr(ctx, argv[0], "_isBuffer");
  bool is_buffer = JS_ToBool(ctx, is_buffer_marker);
  JS_FreeValue(ctx, is_buffer_marker);

  if (is_buffer) {
    return JS_TRUE;
  }

  // Fallback: Check if it's a Uint8Array (our Buffer implementation)
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue uint8_array_ctor = JS_GetPropertyStr(ctx, global, "Uint8Array");
  JS_FreeValue(ctx, global);

  if (!JS_IsException(uint8_array_ctor) && !JS_IsUndefined(uint8_array_ctor)) {
    int is_uint8_array = JS_IsInstanceOf(ctx, argv[0], uint8_array_ctor);
    JS_FreeValue(ctx, uint8_array_ctor);
    return JS_NewBool(ctx, is_uint8_array > 0);
  }

  JS_FreeValue(ctx, uint8_array_ctor);
  return JS_FALSE;
}

// Buffer constructor function
static JSValue js_buffer_constructor(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "Buffer constructor requires at least 1 argument");
  }

  // For now, delegate to Buffer.from
  return js_buffer_from(ctx, this_val, argc, argv);
}

// Buffer.byteLength(string[, encoding])
static JSValue js_buffer_byte_length(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "Buffer.byteLength() requires at least 1 argument");
  }

  JSValue arg = argv[0];

  // Handle string input
  if (JS_IsString(arg)) {
    // Use the full byte length (not strlen) so embedded NULs are counted.
    size_t str_len;
    const char* str = JS_ToCStringLen(ctx, &str_len, arg);
    if (!str) {
      return JS_EXCEPTION;
    }

    // Determine encoding (second argument). Defaults to UTF-8.
    buffer_encoding_t enc = BUFFER_ENC_UTF8;
    if (argc > 1 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1])) {
      if (JS_IsString(argv[1])) {
        const char* enc_str = JS_ToCString(ctx, argv[1]);
        if (!enc_str) {
          JS_FreeCString(ctx, str);
          return JS_EXCEPTION;
        }
        enc = buffer_normalize_encoding(enc_str);
        if (enc == BUFFER_ENC_UNKNOWN) {
          JS_ThrowTypeError(ctx, "Unknown encoding: %s", enc_str);
          JS_FreeCString(ctx, enc_str);
          JS_FreeCString(ctx, str);
          return JS_EXCEPTION;
        }
        JS_FreeCString(ctx, enc_str);
      } else {
        JS_FreeCString(ctx, str);
        return JS_ThrowTypeError(ctx, "The \"encoding\" argument must be of type string");
      }
    }

    size_t byte_length = str_len;  // default UTF-8 byte length
    switch (enc) {
      case BUFFER_ENC_UTF8:
        byte_length = str_len;
        break;
      case BUFFER_ENC_ASCII:
      case BUFFER_ENC_LATIN1:
        // One byte per Unicode code point.
        byte_length = buffer_utf8_codepoint_count(str, str_len);
        break;
      case BUFFER_ENC_HEX:
        byte_length = str_len / 2;
        break;
      case BUFFER_ENC_BASE64: {
        size_t out_len = 0;
        uint8_t* decoded = buffer_base64_decode(str, &out_len);
        if (!decoded) {
          JS_FreeCString(ctx, str);
          return JS_ThrowTypeError(ctx, "Invalid base64 string");
        }
        byte_length = out_len;
        free(decoded);
        break;
      }
      case BUFFER_ENC_BASE64URL: {
        size_t out_len = 0;
        uint8_t* decoded = buffer_base64url_decode(str, &out_len);
        if (!decoded) {
          JS_FreeCString(ctx, str);
          return JS_ThrowTypeError(ctx, "Invalid base64url string");
        }
        byte_length = out_len;
        free(decoded);
        break;
      }
      default:
        byte_length = str_len;
        break;
    }

    JS_FreeCString(ctx, str);
    return JS_NewInt64(ctx, (int64_t)byte_length);
  }

  // Handle Buffer/Uint8Array/TypedArray input
  size_t buffer_size;
  uint8_t* buffer_data = get_buffer_data(ctx, arg, &buffer_size);
  if (buffer_data) {
    return JS_NewInt64(ctx, buffer_size);
  }

  // Handle ArrayBuffer input
  JSValue global_obj = JS_GetGlobalObject(ctx);
  JSValue array_buffer_ctor = JS_GetPropertyStr(ctx, global_obj, "ArrayBuffer");
  if (JS_IsInstanceOf(ctx, arg, array_buffer_ctor) > 0) {
    size_t buffer_size;
    uint8_t* buffer = JS_GetArrayBuffer(ctx, &buffer_size, arg);
    JS_FreeValue(ctx, array_buffer_ctor);
    JS_FreeValue(ctx, global_obj);

    if (buffer) {
      return JS_NewInt64(ctx, buffer_size);
    }
  }
  JS_FreeValue(ctx, array_buffer_ctor);
  JS_FreeValue(ctx, global_obj);

  return JS_ThrowTypeError(ctx, "Buffer.byteLength() argument must be a string, Buffer, TypedArray, or ArrayBuffer");
}

// Buffer.concat(list[, totalLength])
static JSValue js_buffer_concat(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "Buffer.concat() requires at least 1 argument");
  }

  if (!JS_IsArray(ctx, argv[0])) {
    return JS_ThrowTypeError(ctx, "First argument must be an array");
  }

  JSValue array = argv[0];
  JSValue length_val = JS_GetPropertyStr(ctx, array, "length");
  int32_t array_length;
  if (JS_ToInt32(ctx, &array_length, length_val) < 0) {
    JS_FreeValue(ctx, length_val);
    return JS_EXCEPTION;
  }
  JS_FreeValue(ctx, length_val);

  // Calculate total length if not provided
  size_t total_length = 0;
  bool length_provided = false;

  if (argc > 1 && !JS_IsUndefined(argv[1])) {
    int32_t provided_length;
    if (JS_ToInt32(ctx, &provided_length, argv[1]) >= 0 && provided_length >= 0) {
      total_length = provided_length;
      length_provided = true;
    }
  }

  if (!length_provided) {
    for (int32_t i = 0; i < array_length; i++) {
      JSValue item = JS_GetPropertyUint32(ctx, array, i);
      size_t item_size;
      uint8_t* item_data = get_buffer_data(ctx, item, &item_size);
      if (item_data) {
        total_length += item_size;
      }
      JS_FreeValue(ctx, item);
    }
  }

  // Create result buffer
  uint8_t* result_data = malloc(total_length);
  if (total_length > 0 && !result_data) {
    return JS_ThrowOutOfMemory(ctx);
  }

  size_t offset = 0;
  for (int32_t i = 0; i < array_length && offset < total_length; i++) {
    JSValue item = JS_GetPropertyUint32(ctx, array, i);
    size_t item_size;
    uint8_t* item_data = get_buffer_data(ctx, item, &item_size);

    if (item_data) {
      size_t copy_size = (offset + item_size > total_length) ? (total_length - offset) : item_size;
      memcpy(result_data + offset, item_data, copy_size);
      offset += copy_size;
    }
    JS_FreeValue(ctx, item);
  }

  JSValue result_buffer = JS_NewArrayBuffer(ctx, result_data, total_length, js_buffer_data_free, NULL, false);
  if (JS_IsException(result_buffer)) {
    free(result_data);
    return JS_EXCEPTION;
  }

  JSValue uint8_array = create_uint8_array(ctx, result_buffer);
  JS_FreeValue(ctx, result_buffer);
  return uint8_array;
}

// Buffer.prototype.copy(target[, targetStart[, sourceStart[, sourceEnd]]])
// Copies data from this buffer to target. Returns the number of bytes copied.
// This is a Node.js Buffer method not available on standard TypedArrays.
static JSValue js_buffer_copy(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  size_t src_size;
  uint8_t* src_data = get_buffer_data(ctx, this_val, &src_size);
  if (!src_data) {
    return JS_ThrowTypeError(ctx, "copy: source is not a valid buffer");
  }

  if (argc < 1 || JS_IsUndefined(argv[0])) {
    return JS_ThrowTypeError(ctx, "copy: target argument is required");
  }

  size_t tgt_size;
  uint8_t* tgt_data = get_buffer_data(ctx, argv[0], &tgt_size);
  if (!tgt_data) {
    return JS_ThrowTypeError(ctx, "copy: target is not a valid buffer");
  }

  // Parse targetStart (default 0)
  int64_t target_start = 0;
  if (argc > 1 && !JS_IsUndefined(argv[1])) {
    JS_ToInt64(ctx, &target_start, argv[1]);
  }
  if (target_start < 0) target_start = 0;
  if ((size_t)target_start > tgt_size) target_start = tgt_size;

  // Parse sourceStart (default 0)
  int64_t source_start = 0;
  if (argc > 2 && !JS_IsUndefined(argv[2])) {
    JS_ToInt64(ctx, &source_start, argv[2]);
  }
  if (source_start < 0) source_start = 0;
  if ((size_t)source_start > src_size) source_start = src_size;

  // Parse sourceEnd (default src_size)
  int64_t source_end = (int64_t)src_size;
  if (argc > 3 && !JS_IsUndefined(argv[3])) {
    JS_ToInt64(ctx, &source_end, argv[3]);
  }
  if (source_end < 0) source_end = 0;
  if ((size_t)source_end > src_size) source_end = src_size;

  // Calculate copy length
  int64_t copy_len = source_end - source_start;
  if (copy_len <= 0) return JS_NewInt32(ctx, 0);

  // Clamp to target size
  if (target_start + copy_len > (int64_t)tgt_size) {
    copy_len = (int64_t)tgt_size - target_start;
  }
  if (copy_len <= 0) return JS_NewInt32(ctx, 0);

  // Perform the copy
  memcpy(tgt_data + target_start, src_data + source_start, (size_t)copy_len);

  return JS_NewInt32(ctx, (int32_t)copy_len);
}

// CommonJS module export
// buffer.isAscii(input) — true if all bytes < 0x80
static JSValue js_buffer_is_ascii(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1 || !JS_IsString(argv[0])) return JS_FALSE;
  const char* s = JS_ToCString(ctx, argv[0]);
  if (!s) return JS_FALSE;
  bool ascii = true;
  for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
    if (*p >= 0x80) { ascii = false; break; }
  }
  JS_FreeCString(ctx, s);
  return JS_NewBool(ctx, ascii);
}

// buffer.isUtf8(input) — validate UTF-8 byte sequence
static JSValue js_buffer_is_utf8(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1 || !JS_IsString(argv[0])) return JS_FALSE;
  const char* s = JS_ToCString(ctx, argv[0]);
  if (!s) return JS_FALSE;
  const unsigned char* p = (const unsigned char*)s;
  bool ok = true;
  while (*p) {
    unsigned char c = *p;
    if (c < 0x80) { p++; continue; }
    int extra = 0; unsigned int cp = 0; unsigned int min = 0;
    if ((c & 0xE0) == 0xC0) { extra = 1; cp = c & 0x1F; min = 0x80; }
    else if ((c & 0xF0) == 0xE0) { extra = 2; cp = c & 0x0F; min = 0x800; }
    else if ((c & 0xF8) == 0xF0) { extra = 3; cp = c & 0x07; min = 0x10000; }
    else { ok = false; break; }
    p++;
    for (int i = 0; i < extra; i++) {
      if ((*p & 0xC0) != 0x80) { ok = false; break; }
      cp = (cp << 6) | (*p & 0x3F);
      p++;
    }
    if (!ok || cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) { ok = false; break; }
  }
  JS_FreeCString(ctx, s);
  return JS_NewBool(ctx, ok);
}

JSValue JSRT_InitNodeBuffer(JSContext* ctx) {
  JSValue buffer_obj = JS_NewObject(ctx);

  // Create Buffer constructor function
  JSValue Buffer = JS_NewCFunction2(ctx, js_buffer_constructor, "Buffer", 1, JS_CFUNC_constructor, 0);

  // Ensure Buffer.prototype exists and inherits from Uint8Array.prototype for instanceof checks
  JSValue global_obj = JS_GetGlobalObject(ctx);
  JSValue uint8_array_ctor = JS_GetPropertyStr(ctx, global_obj, "Uint8Array");
  JSValue uint8_array_proto = JS_UNDEFINED;
  if (JS_IsFunction(ctx, uint8_array_ctor)) {
    uint8_array_proto = JS_GetPropertyStr(ctx, uint8_array_ctor, "prototype");
  }

  if (JS_IsObject(uint8_array_proto)) {
    JS_SetPropertyStr(ctx, Buffer, "prototype", JS_DupValue(ctx, uint8_array_proto));

    // Add Buffer methods to Uint8Array.prototype so that ALL Uint8Array instances
    // (including those returned by zlib/crypto/slice/subarray) have Buffer-compatible
    // methods. In jsrt, Uint8Array is used as the Buffer implementation, so this is
    // the correct approach.
    JS_SetPropertyStr(ctx, uint8_array_proto, "toString",
                      JS_NewCFunction(ctx, js_buffer_to_string, "toString", 3));
    // Override indexOf to support string and Buffer arguments (not just numbers)
    JS_SetPropertyStr(ctx, uint8_array_proto, "indexOf",
                      JS_NewCFunction(ctx, js_buffer_index_of, "indexOf", 3));
    // Add Buffer.prototype.copy - Node.js Buffer method for copying data between
    // buffers. Needed by many Node.js-compatible libraries (e.g. CNTV WASM proxy).
    JS_SetPropertyStr(ctx, uint8_array_proto, "copy",
                      JS_NewCFunction(ctx, js_buffer_copy, "copy", 4));
  } else {
    JS_SetPropertyStr(ctx, Buffer, "prototype", JS_NewObject(ctx));
  }

  if (JS_SetPropertyStr(ctx, global_obj, "Buffer", JS_DupValue(ctx, Buffer)) < 0) {
    JS_FreeValue(ctx, uint8_array_proto);
    JS_FreeValue(ctx, uint8_array_ctor);
    JS_FreeValue(ctx, global_obj);
    JS_FreeValue(ctx, Buffer);
    return JS_EXCEPTION;
  }

  JS_FreeValue(ctx, uint8_array_proto);
  JS_FreeValue(ctx, uint8_array_ctor);
  JS_FreeValue(ctx, global_obj);

  // Static methods on Buffer
  JS_SetPropertyStr(ctx, Buffer, "alloc", JS_NewCFunction(ctx, js_buffer_alloc, "alloc", 3));
  JS_SetPropertyStr(ctx, Buffer, "allocUnsafe", JS_NewCFunction(ctx, js_buffer_alloc_unsafe, "allocUnsafe", 1));
  JS_SetPropertyStr(ctx, Buffer, "from", JS_NewCFunction(ctx, js_buffer_from, "from", 2));
  JS_SetPropertyStr(ctx, Buffer, "isBuffer", JS_NewCFunction(ctx, js_buffer_is_buffer, "isBuffer", 1));
  JS_SetPropertyStr(ctx, Buffer, "concat", JS_NewCFunction(ctx, js_buffer_concat, "concat", 2));
  JS_SetPropertyStr(ctx, Buffer, "byteLength", JS_NewCFunction(ctx, js_buffer_byte_length, "byteLength", 2));

  // Export Buffer as both named and default export for CommonJS
  JS_SetPropertyStr(ctx, buffer_obj, "Buffer", JS_DupValue(ctx, Buffer));
  // Also export static methods at module level (Node.js compatibility)
  JS_SetPropertyStr(ctx, buffer_obj, "isBuffer", JS_DupValue(ctx, JS_GetPropertyStr(ctx, Buffer, "isBuffer")));
  JS_SetPropertyStr(ctx, buffer_obj, "concat", JS_DupValue(ctx, JS_GetPropertyStr(ctx, Buffer, "concat")));
  JS_SetPropertyStr(ctx, buffer_obj, "alloc", JS_DupValue(ctx, JS_GetPropertyStr(ctx, Buffer, "alloc")));
  JS_SetPropertyStr(ctx, buffer_obj, "allocUnsafe", JS_DupValue(ctx, JS_GetPropertyStr(ctx, Buffer, "allocUnsafe")));
  JS_SetPropertyStr(ctx, buffer_obj, "from", JS_DupValue(ctx, JS_GetPropertyStr(ctx, Buffer, "from")));
  JS_SetPropertyStr(ctx, buffer_obj, "byteLength", JS_DupValue(ctx, JS_GetPropertyStr(ctx, Buffer, "byteLength")));

  // Additional Node buffer module exports (atob/btoa/Blob/File/transcode/isAscii/isUtf8/SlowBuffer...)
  JSValue global2 = JS_GetGlobalObject(ctx);
  const char* passthrough[] = {"atob", "btoa", "Blob", "File"};
  for (unsigned i = 0; i < sizeof(passthrough) / sizeof(passthrough[0]); i++) {
    JSValue g = JS_GetPropertyStr(ctx, global2, passthrough[i]);
    if (!JS_IsUndefined(g)) JS_SetPropertyStr(ctx, buffer_obj, passthrough[i], g);
    else JS_FreeValue(ctx, g);
  }
  JS_FreeValue(ctx, global2);
  JS_SetPropertyStr(ctx, buffer_obj, "isAscii", JS_NewCFunction(ctx, js_buffer_is_ascii, "isAscii", 1));
  JS_SetPropertyStr(ctx, buffer_obj, "isUtf8", JS_NewCFunction(ctx, js_buffer_is_utf8, "isUtf8", 1));
  JS_SetPropertyStr(ctx, buffer_obj, "SlowBuffer", JS_DupValue(ctx, Buffer));  // alias
  JS_SetPropertyStr(ctx, buffer_obj, "INSPECT_MAX_BYTES", JS_NewInt32(ctx, 50));
  JS_SetPropertyStr(ctx, buffer_obj, "transcode",
                    JS_NewCFunction(ctx, js_buffer_from, "transcode", 3));  // best-effort alias
  JS_SetPropertyStr(ctx, buffer_obj, "resolveObjectURL",
                    JS_NewCFunction(ctx, js_buffer_is_buffer, "resolveObjectURL", 1));  // stub

  // Add constants object (Node.js buffer.constants)
  JSValue constants_obj = JS_NewObject(ctx);
  // V8's maximum string length is 2^28 - 16 = 268435440
  JS_SetPropertyStr(ctx, constants_obj, "MAX_STRING_LENGTH", JS_NewInt32(ctx, 268435440));
  // Maximum buffer length
  JS_SetPropertyStr(ctx, constants_obj, "MAX_LENGTH", JS_NewInt32(ctx, 2147483647));
  JS_SetPropertyStr(ctx, buffer_obj, "constants", constants_obj);

  // kMaxLength and kStringMaxLength (legacy)
  JS_SetPropertyStr(ctx, buffer_obj, "kMaxLength", JS_NewInt32(ctx, 2147483647));
  JS_SetPropertyStr(ctx, buffer_obj, "kStringMaxLength", JS_NewInt32(ctx, 268435440));

  JS_SetPropertyStr(ctx, buffer_obj, "default", Buffer);

  return buffer_obj;
}

// ES Module initialization
int js_node_buffer_init(JSContext* ctx, JSModuleDef* m) {
  JSValue buffer_module = JSRT_InitNodeBuffer(ctx);

  // Get the Buffer constructor from the module
  JSValue Buffer = JS_GetPropertyStr(ctx, buffer_module, "Buffer");

  // Export Buffer as both named and default export for ES modules
  JS_SetModuleExport(ctx, m, "Buffer", JS_DupValue(ctx, Buffer));
  JS_SetModuleExport(ctx, m, "default", JS_DupValue(ctx, Buffer));

  // Export static methods at module level
  JSValue tmp;
  tmp = JS_GetPropertyStr(ctx, buffer_module, "isBuffer");
  JS_SetModuleExport(ctx, m, "isBuffer", tmp);
  tmp = JS_GetPropertyStr(ctx, buffer_module, "isEncoding");
  JS_SetModuleExport(ctx, m, "isEncoding", tmp);
  tmp = JS_GetPropertyStr(ctx, buffer_module, "byteLength");
  JS_SetModuleExport(ctx, m, "byteLength", tmp);
  tmp = JS_GetPropertyStr(ctx, buffer_module, "concat");
  JS_SetModuleExport(ctx, m, "concat", tmp);
  tmp = JS_GetPropertyStr(ctx, buffer_module, "from");
  JS_SetModuleExport(ctx, m, "from", tmp);
  tmp = JS_GetPropertyStr(ctx, buffer_module, "alloc");
  JS_SetModuleExport(ctx, m, "alloc", tmp);
  tmp = JS_GetPropertyStr(ctx, buffer_module, "allocUnsafe");
  JS_SetModuleExport(ctx, m, "allocUnsafe", tmp);
  tmp = JS_GetPropertyStr(ctx, buffer_module, "allocUnsafeSlow");
  JS_SetModuleExport(ctx, m, "allocUnsafeSlow", tmp);
  tmp = JS_GetPropertyStr(ctx, buffer_module, "compare");
  JS_SetModuleExport(ctx, m, "compare", tmp);
  tmp = JS_GetPropertyStr(ctx, buffer_module, "SlowBuffer");
  JS_SetModuleExport(ctx, m, "SlowBuffer", tmp);
  tmp = JS_GetPropertyStr(ctx, buffer_module, "constants");
  JS_SetModuleExport(ctx, m, "constants", tmp);
  tmp = JS_GetPropertyStr(ctx, buffer_module, "kMaxLength");
  JS_SetModuleExport(ctx, m, "kMaxLength", tmp);
  tmp = JS_GetPropertyStr(ctx, buffer_module, "kStringMaxLength");
  JS_SetModuleExport(ctx, m, "kStringMaxLength", tmp);

  JS_FreeValue(ctx, Buffer);
  JS_FreeValue(ctx, buffer_module);
  return 0;
}
