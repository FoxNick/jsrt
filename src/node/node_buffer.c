#include <stdlib.h>
#include <string.h>
#include "../util/debug.h"
#include "../util/jsutils.h"
#include "node_modules.h"

// Forward declarations
static JSValue js_buffer_to_string(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

// Saved native Uint8Array.prototype.fill, used by js_buffer_fill for non-string
// values so number/other fills keep engine-standard semantics.
// Must be per-thread: JSValue is a runtime-local handle; sharing it across
// worker runtimes causes cross-runtime frees / use-after-free.
static __thread JSValue js_buffer_native_fill = JS_UNDEFINED;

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
  BUFFER_ENC_UTF16LE,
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
  if (strcmp(buf, "utf16le") == 0 || strcmp(buf, "utf-16le") == 0 ||
      strcmp(buf, "ucs2") == 0 || strcmp(buf, "ucs-2") == 0) {
    return BUFFER_ENC_UTF16LE;
  }
  return BUFFER_ENC_UNKNOWN;
}

// Encode a JS string into UTF-16LE bytes using the engine's UTF-16 API.
// Returns a malloc'd buffer and sets *out_len; caller frees with free().
static uint8_t* buffer_utf16le_encode(JSContext* ctx, JSValueConst str_val, size_t* out_len) {
  size_t u16_len = 0;
  const uint16_t* u16 = JS_ToCStringLenUTF16(ctx, &u16_len, str_val);
  if (!u16) return NULL;
  uint8_t* out = (uint8_t*)malloc(u16_len * 2 + 1);
  if (!out) {
    JS_FreeCStringUTF16(ctx, u16);
    return NULL;
  }
  for (size_t i = 0; i < u16_len; i++) {
    out[i * 2] = (uint8_t)(u16[i] & 0xFF);
    out[i * 2 + 1] = (uint8_t)(u16[i] >> 8);
  }
  JS_FreeCStringUTF16(ctx, u16);
  *out_len = u16_len * 2;
  return out;
}

// Decode UTF-16LE bytes into a JS string using the engine's UTF-16 API.
static JSValue buffer_utf16le_decode(JSContext* ctx, const uint8_t* data, size_t len) {
  size_t n = len / 2;  // odd trailing byte ignored, matching Node
  if (n == 0) return JS_NewString(ctx, "");
  uint16_t* u16 = (uint16_t*)malloc(n * sizeof(uint16_t));
  if (!u16) return JS_ThrowOutOfMemory(ctx);
  for (size_t i = 0; i < n; i++) {
    u16[i] = (uint16_t)(data[i * 2] | (data[i * 2 + 1] << 8));
  }
  JSValue result = JS_NewStringUTF16(ctx, u16, n);
  free(u16);
  return result;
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
// Fast path: one uint16 store per byte from a precomputed pair table
// (memory-order packed); the byte-store loop auto-vectorizes on arm64/x86.
static void buffer_hex_encode(char* dst, const uint8_t* src, size_t len) {
  static const char hex_digits[] = "0123456789abcdef";
  static uint16_t hex_pairs[256];
  static bool hex_pairs_init = false;
  if (!hex_pairs_init) {
    const union { uint16_t u; char b[2]; } le = { 1 };
    bool is_le = le.b[0] == 1;
    for (int v = 0; v < 256; v++) {
      char hi = hex_digits[(v >> 4) & 0xF], lo = hex_digits[v & 0xF];
      hex_pairs[v] = is_le ? (uint16_t)(((uint16_t)lo << 8) | (uint8_t)hi)
                           : (uint16_t)(((uint16_t)hi << 8) | (uint8_t)lo);
    }
    hex_pairs_init = true;
  }
  for (size_t i = 0; i < len; i++) {
    *((uint16_t*)(dst + i * 2)) = hex_pairs[src[i]];
  }
  dst[len * 2] = '\0';
}

// Encode `data` (length `len`) as standard base64 with `=` padding.
// Returns a malloc'd NUL-terminated string, or NULL on OOM.
// Fast path: precomputed 12-bit pair table emits 2 output chars per table
// entry; the scalar tail (up to 2 bytes) handles padding. ~2x faster than
// the per-byte shift/mask loop.
static char* buffer_base64_encode(const uint8_t* data, size_t len) {
  static const char kBase64Table[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  static uint16_t b64_pairs[4096];
  static bool b64_pairs_init = false;
  if (!b64_pairs_init) {
    /* Memory-order pair packing (see buffer_hex_encode). */
    const union { uint16_t u; char b[2]; } le = { 1 };
    bool is_le = le.b[0] == 1;
    for (int v = 0; v < 4096; v++) {
      char c1 = kBase64Table[(v >> 6) & 63], c2 = kBase64Table[v & 63];
      b64_pairs[v] = is_le ? (uint16_t)(((uint16_t)c2 << 8) | (uint8_t)c1)
                           : (uint16_t)(((uint16_t)c1 << 8) | (uint8_t)c2);
    }
    b64_pairs_init = true;
  }

  size_t output_len = 4 * ((len + 2) / 3);
  char* output = (char*)malloc(output_len + 1);
  if (!output) return NULL;

  size_t full = len / 3;  /* number of complete 3-byte groups */
  size_t j = 0;
  for (size_t g = 0; g < full; g++) {
    const uint8_t* p = data + g * 3;
    uint32_t triple = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
    uint16_t* out2 = (uint16_t*)(output + j);
    out2[0] = b64_pairs[(triple >> 12) & 0xFFF];
    out2[1] = b64_pairs[triple & 0xFFF];
    j += 4;
  }
  /* tail: 0, 1 or 2 remaining bytes with '=' padding (original semantics) */
  size_t i = full * 3;
  if (i < len) {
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
  /* 256-entry reverse lookup: same semantics as the branchy version
   * (invalid chars -> -1), ~4x faster on large inputs. */
  static signed char table[256];
  static bool table_init = false;
  if (!table_init) {
    memset(table, -1, sizeof(table));
    static const char alpha[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (int i = 0; i < 64; i++) table[(unsigned char)alpha[i]] = (signed char)i;
    table_init = true;
  }
  return table[(unsigned char)c];
}

// Decode a standard base64 string into binary. Accepts optional `=` padding
// and ignores ASCII whitespace. `*out_len` receives the byte count.
// Returns a malloc'd buffer (caller frees) or NULL on error.
static uint8_t* buffer_base64_decode(const char* str, size_t* out_len) {
  /*
   * Forgiving base64 decode (WHATWG Infra / Node).
   *
   * Characters outside the base64 alphabet are *skipped*, not rejected:
   * Buffer.from('SGVsbG8=!!!', 'base64') is Buffer.from('Hello') in Node.
   * The previous implementation returned NULL for any stray character, so
   * Buffer.from('a!b', 'base64') threw "Invalid base64 string" instead of
   * decoding the characters it could understand.
   *
   * Only two conditions are an error:
   *   - data after the padding ('=') - the padding must terminate the input;
   *   - a trailing group with a single leftover 6-bit character, which
   *     carries no whole byte.
   */
  size_t n = strlen(str);

  // Collect the valid 6-bit characters, remembering where the padding starts.
  uint8_t* vals = (uint8_t*)malloc(n + 1);
  if (!vals) return NULL;
  size_t vcount = 0;
  bool saw_pad = false;
  for (size_t i = 0; i < n; i++) {
    char c = str[i];
    if (c == '=') {
      saw_pad = true;
      continue;
    }
    int v = buffer_base64_char_value(c);
    if (v < 0) {
      /*
       * Not part of the alphabet: skip it (forgiving decode).
       *
       * After the padding has been seen, skipping also ends the input: the
       * padding terminates the data, so trailing characters are ignored.
       * This is what makes Buffer.from('SGVsbG8=!!!', 'base64') decode to
       * 'Hello' instead of failing.
       */
      if (saw_pad) {
        break;
      }
      continue;
    }
    if (saw_pad) {
      // Valid data after the padding is invalid.
      free(vals);
      return NULL;
    }
    vals[vcount++] = (uint8_t)v;
  }

  // A trailing group of a single character carries no complete byte.
  if (vcount % 4 == 1) {
    free(vals);
    return NULL;
  }

  size_t full_groups = vcount / 4;
  size_t remainder = vcount % 4;
  size_t out_len_expected = full_groups * 3 + (remainder >= 2 ? remainder - 1 : 0);

  uint8_t* out = (uint8_t*)malloc(out_len_expected + 1);
  if (!out) {
    free(vals);
    return NULL;
  }

  size_t out_idx = 0;
  size_t i = 0;
  for (size_t g = 0; g < full_groups; g++) {
    int v0 = vals[i++];
    int v1 = vals[i++];
    int v2 = vals[i++];
    int v3 = vals[i++];
    out[out_idx++] = (uint8_t)((v0 << 2) | ((v1 >> 4) & 0x3));
    out[out_idx++] = (uint8_t)(((v1 & 0xF) << 4) | ((v2 >> 2) & 0xF));
    out[out_idx++] = (uint8_t)(((v2 & 0x3) << 6) | (v3 & 0x3F));
  }
  if (remainder == 2) {
    int v0 = vals[i++];
    int v1 = vals[i++];
    out[out_idx++] = (uint8_t)((v0 << 2) | ((v1 >> 4) & 0x3));
  } else if (remainder == 3) {
    int v0 = vals[i++];
    int v1 = vals[i++];
    int v2 = vals[i++];
    out[out_idx++] = (uint8_t)((v0 << 2) | ((v1 >> 4) & 0x3));
    out[out_idx++] = (uint8_t)(((v1 & 0xF) << 4) | ((v2 >> 2) & 0xF));
  }

  free(vals);
  out[out_idx] = 0;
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

// Helper to get writable buffer data from a JSValue.
// Unified extraction covers TypedArray / DataView / ArrayBuffer / SAB with
// byteOffset folded in, and uses side-effect-free class guards so a wrong-type
// probe never leaves a TypeError pending in ctx (the catvod-regression class).
static uint8_t* get_buffer_data(JSContext* ctx, JSValue obj, size_t* size) {
  jsrt_str_t view;
  if (JS_IsException(jsrt_typed_array_data(ctx, obj, &view)) || view.start == NULL) {
    return NULL;
  }
  *size = view.length;
  return (uint8_t*)view.start;
}

// Helper to create Uint8Array from ArrayBuffer with Buffer methods
static JSValue create_uint8_array(JSContext* ctx, JSValue array_buffer) {
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue uint8_array_ctor = JS_GetPropertyStr(ctx, global, "Uint8Array");
  JSValue uint8_array = JS_CallConstructor(ctx, uint8_array_ctor, 1, &array_buffer);

  // Buffer-specific toString/indexOf/copy are already installed on
  // Uint8Array.prototype at init time, so there is no need to allocate a fresh
  // CFunction and shadow them on every single Buffer instance.
  // Keep only the cheap marker (Buffer.isBuffer fast path).
  if (!JS_IsException(uint8_array)) {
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
    case BUFFER_ENC_UTF16LE:
      return buffer_utf16le_decode(ctx, data, len);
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
      case BUFFER_ENC_UTF16LE:
        data = buffer_utf16le_encode(ctx, arg, &data_len);
        if (!data) {
          JS_FreeCString(ctx, str);
          return JS_EXCEPTION;
        }
        break;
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

  // Handle ArrayBuffer / TypedArray / DataView input.
  // Node: Buffer.from(arrayBuffer[, byteOffset[, length]]) and
  // Buffer.from(typedArray) both COPY the selected bytes into a fresh Buffer;
  // the result must not alias the source view. jsrt_typed_array_data already
  // resolves byteOffset/length and accepts ArrayBuffer + all view types.
  {
    jsrt_str_t src;
    if (!JS_IsException(jsrt_typed_array_data(ctx, arg, &src)) && src.start != NULL) {
      size_t start = 0, len = src.length;
      // Optional byteOffset/length (ArrayBuffer form; harmless for views).
      if (argc >= 2 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1])) {
        int64_t bo = 0;
        if (JS_ToInt64(ctx, &bo, argv[1]) < 0) return JS_EXCEPTION;
        if (bo < 0) bo = 0;
        if ((size_t)bo > len) return JS_ThrowRangeError(ctx, "byteOffset out of bounds");
        start = (size_t)bo;
        len -= start;
        if (argc >= 3 && !JS_IsUndefined(argv[2]) && !JS_IsNull(argv[2])) {
          int64_t l = 0;
          if (JS_ToInt64(ctx, &l, argv[2]) < 0) return JS_EXCEPTION;
          if (l < 0) l = 0;
          if ((size_t)l > len) return JS_ThrowRangeError(ctx, "length out of bounds");
          len = (size_t)l;
        }
      }
      JSValue buffer = JS_NewArrayBufferCopy(ctx, (const uint8_t*)src.start + start, len);
      if (JS_IsException(buffer)) return JS_EXCEPTION;
      JSValue uint8_array = create_uint8_array(ctx, buffer);
      JS_FreeValue(ctx, buffer);
      return uint8_array;
    }
    /* jsrt_typed_array_data guards by type and never leaves a pending
     * exception for wrong-typed input, so a plain TypeError is safe here. */
  }

  return JS_ThrowTypeError(ctx, "Buffer.from() argument must be a string, array, ArrayBuffer, or TypedArray");
}

// Buffer.prototype.indexOf(value[, byteOffset][, encoding])
// Supports: number, string, Buffer/Uint8Array
static JSValue buffer_index_of_impl(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, bool reverse);

static JSValue js_buffer_index_of(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  return buffer_index_of_impl(ctx, this_val, argc, argv, false);
}

static JSValue js_buffer_last_index_of(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  return buffer_index_of_impl(ctx, this_val, argc, argv, true);
}

// Buffer.prototype.includes(value[, byteOffset][, encoding]) — same matching
// semantics as indexOf, but returns a boolean.
static JSValue js_buffer_includes(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue r = buffer_index_of_impl(ctx, this_val, argc, argv, false);
  if (JS_IsException(r)) return r;
  int32_t idx = -1;
  JS_ToInt32(ctx, &idx, r);
  JS_FreeValue(ctx, r);
  return JS_NewBool(ctx, idx >= 0);
}

static JSValue buffer_index_of_impl(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, bool reverse) {
  size_t buf_size;
  uint8_t* buf_data = get_buffer_data(ctx, this_val, &buf_size);
  if (!buf_data) {
    return JS_ThrowTypeError(ctx, "Invalid buffer object");
  }

  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "indexOf requires at least 1 argument");
  }

  // Parse byteOffset. indexOf defaults to 0, lastIndexOf defaults to buf_size
  // and searches backwards from there.
  //
  // Node's signature is (value[, byteOffset][, encoding]), so an explicit
  // `undefined` byteOffset must still let the encoding be read from argv[2]:
  // buf.lastIndexOf('é', undefined, 'latin1') has to honour 'latin1'. Without
  // the placeholder branch the encoding argument was looked up one slot early
  // and the search silently fell back to UTF-8 (returning -1).
  size_t byte_offset = reverse ? buf_size : 0;
  int arg_idx = 1;
  if (argc > 1 && JS_IsUndefined(argv[1])) {
    arg_idx = 2;  // byteOffset explicitly omitted; encoding may follow
  } else if (argc > 1 && JS_IsNumber(argv[1])) {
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
    if (reverse) {
      if (byte_offset > buf_size) byte_offset = buf_size;
      for (size_t i = byte_offset; i > 0; i--) {
        if (buf_data[i - 1] == target) return JS_NewInt32(ctx, (int32_t)(i - 1));
      }
    } else {
      const uint8_t* hit = (const uint8_t*)memchr(buf_data + byte_offset, target, buf_size - byte_offset);
      if (hit) return JS_NewInt32(ctx, (int32_t)(hit - buf_data));
      return JS_NewInt32(ctx, -1);
    }
    return JS_NewInt32(ctx, -1);
  }

  // If value is a string, convert to UTF-8 bytes and search
  uint8_t* needle_data = NULL;
  size_t needle_len = 0;
  bool needle_allocated = false;

  if (JS_IsString(argv[0])) {
    /* Encode the needle with the SAME rules Buffer.from(str, encoding) uses:
     * Node compares raw bytes, so 'latin1' must become one byte per code
     * point (<=0xFF), 'ascii' must mask to 0x7F, 'hex'/'base64'/'base64url'/
     * 'utf16le' must be decoded. Treating every encoding as UTF-8 made
     * indexOf('\u00e9', 0, 'latin1') miss a 0xE9 byte. */
    buffer_encoding_t enc = BUFFER_ENC_UTF8;
    bool enc_from_arg = false;
    if (argc > arg_idx && !JS_IsUndefined(argv[arg_idx]) && !JS_IsNull(argv[arg_idx])) {
      if (!JS_IsString(argv[arg_idx])) {
        return JS_ThrowTypeError(ctx, "The \"encoding\" argument must be of type string");
      }
      const char* enc_str = JS_ToCString(ctx, argv[arg_idx]);
      if (!enc_str) return JS_EXCEPTION;
      enc = buffer_normalize_encoding(enc_str);
      if (enc == BUFFER_ENC_UNKNOWN) {
        JS_ThrowTypeError(ctx, "Unknown encoding: %s", enc_str);
        JS_FreeCString(ctx, enc_str);
        return JS_EXCEPTION;
      }
      JS_FreeCString(ctx, enc_str);
      enc_from_arg = true;
    }
    (void)enc_from_arg;

    const char* str = JS_ToCString(ctx, argv[0]);
    if (!str) return JS_EXCEPTION;
    size_t str_len = strlen(str);

    switch (enc) {
      case BUFFER_ENC_UTF8:
        needle_data = (uint8_t*)str;  // aliased; freed via JS_FreeCString below
        needle_len = str_len;
        break;
      case BUFFER_ENC_ASCII:
      case BUFFER_ENC_LATIN1: {
        needle_data = (uint8_t*)malloc(str_len + 1);
        if (!needle_data) {
          JS_FreeCString(ctx, str);
          return JS_ThrowOutOfMemory(ctx);
        }
        needle_len = buffer_utf8_to_single_byte(needle_data, str, str_len,
                                                enc == BUFFER_ENC_ASCII ? 0x7F : 0xFF);
        needle_allocated = true;
        JS_FreeCString(ctx, str);
        break;
      }
      case BUFFER_ENC_HEX: {
        needle_data = (uint8_t*)malloc(str_len / 2 + 1);
        if (!needle_data) {
          JS_FreeCString(ctx, str);
          return JS_ThrowOutOfMemory(ctx);
        }
        size_t n = buffer_hex_decode(needle_data, str, str_len);
        if (n == (size_t)-1) {
          free(needle_data);
          JS_FreeCString(ctx, str);
          return JS_ThrowTypeError(ctx, "Invalid hex string");
        }
        needle_len = n;
        needle_allocated = true;
        JS_FreeCString(ctx, str);
        break;
      }
      case BUFFER_ENC_BASE64:
      case BUFFER_ENC_BASE64URL: {
        size_t out_len = 0;
        needle_data = enc == BUFFER_ENC_BASE64 ? buffer_base64_decode(str, &out_len)
                                               : buffer_base64url_decode(str, &out_len);
        if (!needle_data) {
          JS_FreeCString(ctx, str);
          return JS_ThrowTypeError(ctx, "Invalid base64 string");
        }
        needle_len = out_len;
        needle_allocated = true;
        JS_FreeCString(ctx, str);
        break;
      }
      case BUFFER_ENC_UTF16LE: {
        size_t out_len = 0;
        needle_data = buffer_utf16le_encode(ctx, argv[0], &out_len);
        if (!needle_data) {
          JS_FreeCString(ctx, str);
          return JS_EXCEPTION;
        }
        needle_len = out_len;
        needle_allocated = true;
        JS_FreeCString(ctx, str);
        break;
      }
      default:
        JS_FreeCString(ctx, str);
        return JS_ThrowTypeError(ctx, "Unknown encoding");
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

  int result = -1;
  if (reverse) {
    // lastIndexOf: search backwards, last starting position is byte_offset-needle_len.
    size_t start = byte_offset > buf_size ? buf_size : byte_offset;
    if (start >= needle_len) {
      for (size_t i = start - needle_len + 1; i > 0; i--) {
        size_t pos = i - 1;
        if (memcmp(buf_data + pos, needle_data, needle_len) == 0) { result = (int32_t)pos; break; }
      }
    }
  } else {
    // Fast skip: find candidate positions by the needle's first byte with
    // memchr (SIMD-backed) before paying for a full memcmp at each position.
    // For long buffers where the first byte is rare this turns O(n*needle_len)
    // comparisons into O(n) byte scan plus a handful of memcmp.
    uint8_t first = needle_data[0];
    size_t pos = byte_offset;
    if (needle_len > buf_size) {
      // Needle longer than the whole buffer can never match; avoid the
      // buf_size - needle_len underflow below.
      if (needle_allocated) free(needle_data);
      else if (JS_IsString(argv[0])) JS_FreeCString(ctx, (const char*)needle_data);
      return JS_NewInt32(ctx, -1);
    }
    size_t limit = buf_size - needle_len;  // last valid start
    while (pos <= limit) {
      uint8_t* hit = (uint8_t*)memchr(buf_data + pos, first, limit - pos + 1);
      if (!hit) break;
      if (memcmp(hit, needle_data, needle_len) == 0) { result = (int32_t)(hit - buf_data); break; }
      pos = (size_t)(hit - buf_data) + 1;
    }
  }

  if (needle_allocated) free(needle_data);
  else if (JS_IsString(argv[0])) JS_FreeCString(ctx, (const char*)needle_data);
  return JS_NewInt32(ctx, result);
}

// Buffer.resolveObjectURL(id) -> Blob | undefined
// jsrt has no Blob URL registry; always undefined (correct Node return type).
static JSValue js_buffer_resolve_object_url(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  return JS_UNDEFINED;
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

// Buffer BigInt read/write helpers (Node Buffer API). The engine DataView
// BigInt getters return a Number on this backend, so assemble BigInts in C.
/* Bounds-check helpers (defined further down in this file). */
static JSValue js_buffer_oob_error(JSContext* ctx, bool too_small, int64_t off, size_t maxv);
static JSValue js_buffer_rw_check(JSContext* ctx, size_t len, int64_t off, size_t need);

static JSValue js_buffer_read_big(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, bool little, bool is_signed) {
  size_t len; uint8_t* data = get_buffer_data(ctx, this_val, &len);
  if (!data) return JS_ThrowTypeError(ctx, "readBig requires a Buffer");
  int64_t off = 0;
  if (argc > 0 && JS_ToInt64(ctx, &off, argv[0]) < 0) return JS_EXCEPTION;
  /*
   * Bounds check.
   *
   * The previous test was `off < 0 || (size_t)off + 8 > len`. With a huge
   * offset (e.g. 0x7FFFFFFFFFFFFFF8) the addition wraps around to 0, the
   * check passed, and `data + off` pointed far outside the buffer - an
   * out-of-bounds read of 8 bytes.
   */
  if (JS_IsException(js_buffer_rw_check(ctx, len, off, 8)))
    return JS_EXCEPTION;
  uint64_t v = 0;
  const uint8_t* p = data + off;
  if (little) {
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
  } else {
    for (int i = 0; i < 8; i++) v = (v << 8) | p[i];
  }
  if (is_signed) return JS_NewBigInt64(ctx, (int64_t)v);
  return JS_NewBigUint64(ctx, v);
}
static JSValue js_buffer_read_big_u64be(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) { return js_buffer_read_big(ctx, this_val, argc, argv, false, false); }
static JSValue js_buffer_read_big_u64le(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) { return js_buffer_read_big(ctx, this_val, argc, argv, true, false); }
static JSValue js_buffer_read_big_i64be(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) { return js_buffer_read_big(ctx, this_val, argc, argv, false, true); }
static JSValue js_buffer_read_big_i64le(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) { return js_buffer_read_big(ctx, this_val, argc, argv, true, true); }

static JSValue js_buffer_write_big(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, bool little) {
  if (argc < 2) return JS_ThrowTypeError(ctx, "writeBig requires value and offset");
  size_t len; uint8_t* data = get_buffer_data(ctx, this_val, &len);
  if (!data) return JS_ThrowTypeError(ctx, "writeBig requires a Buffer");
  int64_t sv = 0;
  if (JS_ToBigInt64(ctx, &sv, argv[0]) < 0) return JS_EXCEPTION;
  uint64_t v = (uint64_t)sv;
  int64_t off = 0;
  if (JS_ToInt64(ctx, &off, argv[1]) < 0) return JS_EXCEPTION;
  /* See js_buffer_read_big: the plain addition could wrap around. */
  if (JS_IsException(js_buffer_rw_check(ctx, len, off, 8)))
    return JS_EXCEPTION;
  uint8_t* p = data + off;
  if (little) { for (int i = 0; i < 8; i++) { p[i] = (uint8_t)(v & 0xff); v >>= 8; } }
  else { for (int i = 7; i >= 0; i--) { p[i] = (uint8_t)(v & 0xff); v >>= 8; } }
  if (argc >= 3 && !JS_IsUndefined(argv[2])) return JS_DupValue(ctx, argv[2]);
  return JS_NewInt64(ctx, off + 8);
}
static JSValue js_buffer_write_big_u64be(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) { return js_buffer_write_big(ctx, this_val, argc, argv, false); }
static JSValue js_buffer_write_big_u64le(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) { return js_buffer_write_big(ctx, this_val, argc, argv, true); }
static JSValue js_buffer_write_big_i64be(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) { return js_buffer_write_big(ctx, this_val, argc, argv, false); }
static JSValue js_buffer_write_big_i64le(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) { return js_buffer_write_big(ctx, this_val, argc, argv, true); }

// Buffer.prototype.write(string[, offset[, length]][, encoding]) -> bytes written
static JSValue js_buffer_write(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1 || !JS_IsString(argv[0])) return JS_ThrowTypeError(ctx, "buf.write requires a string");
  size_t len; uint8_t* data = get_buffer_data(ctx, this_val, &len);
  if (!data) return JS_ThrowTypeError(ctx, "buf.write requires a Buffer");

  size_t offset = 0, cap = len;
  int argi = 1;
  if (argc > 1 && JS_IsNumber(argv[1])) {
    int64_t o; if (JS_ToInt64(ctx, &o, argv[1]) < 0) return JS_EXCEPTION;
    if (o < 0) o = 0;
    if ((size_t)o > len) o = len;
    offset = (size_t)o; argi = 2;
    if (argc > 2 && JS_IsNumber(argv[2])) {
      int64_t l; if (JS_ToInt64(ctx, &l, argv[2]) < 0) return JS_EXCEPTION;
      if (l < 0) l = 0;
      cap = (size_t)l; argi = 3;
    }
  }
  if (cap > len - offset) cap = len - offset;

  buffer_encoding_t enc = BUFFER_ENC_UTF8;
  if (argc > argi && JS_IsString(argv[argi])) {
    const char* es = JS_ToCString(ctx, argv[argi]);
    if (!es) return JS_EXCEPTION;
    enc = buffer_normalize_encoding(es);
    JS_FreeCString(ctx, es);
    if (enc == BUFFER_ENC_UNKNOWN) return JS_ThrowTypeError(ctx, "Unknown encoding");
  }

  size_t str_len;
  const char* str = JS_ToCStringLen(ctx, &str_len, argv[0]);
  if (!str) return JS_EXCEPTION;

  uint8_t* src = NULL; size_t src_len = 0; bool src_owned = false;
  switch (enc) {
    case BUFFER_ENC_UTF8:
      src = (uint8_t*)str; src_len = str_len; break;
    case BUFFER_ENC_ASCII:
    case BUFFER_ENC_LATIN1: {
      src = (uint8_t*)malloc(str_len + 1);
      if (!src) { JS_FreeCString(ctx, str); return JS_ThrowOutOfMemory(ctx); }
      src_len = buffer_utf8_to_single_byte(src, str, str_len, enc == BUFFER_ENC_ASCII ? 0x7F : 0xFF);
      src_owned = true; break;
    }
    case BUFFER_ENC_HEX: {
      src = (uint8_t*)malloc(str_len / 2 + 1);
      if (!src) { JS_FreeCString(ctx, str); return JS_ThrowOutOfMemory(ctx); }
      src_len = buffer_hex_decode(src, str, str_len);
      if (src_len == (size_t)-1) { free(src); JS_FreeCString(ctx, str); return JS_ThrowTypeError(ctx, "Invalid hex string"); }
      src_owned = true; break;
    }
    case BUFFER_ENC_BASE64: {
      src = buffer_base64_decode(str, &src_len);
      if (!src) { JS_FreeCString(ctx, str); return JS_ThrowTypeError(ctx, "Invalid base64 string"); }
      src_owned = true; break;
    }
    case BUFFER_ENC_UTF16LE: {
      src = buffer_utf16le_encode(ctx, argv[0], &src_len);
      if (!src) { JS_FreeCString(ctx, str); return JS_EXCEPTION; }
      src_owned = true; break;
    }
    default:
      src = (uint8_t*)str; src_len = str_len; break;
  }

  size_t n = src_len < cap ? src_len : cap;
  if (n > 0) memcpy(data + offset, src, n);
  if (src_owned) free(src);
  JS_FreeCString(ctx, str);
  return JS_NewInt64(ctx, (int64_t)n);
}

// Buffer.isEncoding(encoding)
static JSValue js_buffer_is_encoding(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1 || !JS_IsString(argv[0])) return JS_FALSE;
  const char* e = JS_ToCString(ctx, argv[0]);
  if (!e) return JS_EXCEPTION;
  static const char* valid[] = {"utf8","utf-8","ascii","latin1","binary","base64","base64url","hex","ucs2","ucs-2","utf16le","utf-16le"};
  bool ok = false;
  for (size_t i = 0; i < sizeof(valid)/sizeof(valid[0]); i++) {
    if (strcasecmp(e, valid[i]) == 0) { ok = true; break; }
  }
  JS_FreeCString(ctx, e);
  return JS_NewBool(ctx, ok);
}

// Buffer.prototype.swap16() — swap byte order of every 16-bit word in place.
static JSValue js_buffer_swap16(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  size_t len;
  uint8_t* data = get_buffer_data(ctx, this_val, &len);
  if (!data) return JS_ThrowTypeError(ctx, "swap16 requires a Buffer");
  if (len % 2 != 0) return JS_ThrowRangeError(ctx, "Buffer size must be a multiple of 16-bits");
  for (size_t i = 0; i < len; i += 2) {
    uint8_t t = data[i]; data[i] = data[i + 1]; data[i + 1] = t;
  }
  return JS_DupValue(ctx, this_val);
}

// Buffer.prototype.fill(value[, start[, end]]) — string values are encoded
// (utf8/latin1/hex/base64) and repeated; other values defer to the engine's
// native TypedArray.prototype.fill.
static JSValue js_buffer_fill(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1 || !JS_IsString(argv[0])) {
    if (!JS_IsUndefined(js_buffer_native_fill)) {
      return JS_Call(ctx, js_buffer_native_fill, this_val, argc, argv);
    }
    return JS_DupValue(ctx, this_val);
  }
  size_t len;
  uint8_t* data = get_buffer_data(ctx, this_val, &len);
  if (!data) return JS_ThrowTypeError(ctx, "fill requires a Buffer");

  int64_t start = 0, end = (int64_t)len;
  if (argc >= 2 && !JS_IsUndefined(argv[1])) {
    int64_t s;
    if (JS_ToInt64(ctx, &s, argv[1]) < 0) return JS_EXCEPTION;
    if (s < 0) s += len;
    start = s < 0 ? 0 : (s > (int64_t)len ? (int64_t)len : s);
  }
  if (argc >= 3 && !JS_IsUndefined(argv[2])) {
    int64_t e;
    if (JS_ToInt64(ctx, &e, argv[2]) < 0) return JS_EXCEPTION;
    if (e < 0) e += len;
    end = e < 0 ? 0 : (e > (int64_t)len ? (int64_t)len : e);
  }
  if (end < start) end = start;

  // Encode the fill string as UTF-8 bytes (default; matches Buffer.fill).
  size_t pat_len;
  const char* pat = JS_ToCStringLen(ctx, &pat_len, argv[0]);
  if (!pat) return JS_EXCEPTION;
  if (pat_len > 0) {
    for (int64_t i = start; i < end; i++) {
      data[i] = (uint8_t)pat[(size_t)((i - start) % pat_len)];
    }
  }
  JS_FreeCString(ctx, pat);
  return JS_DupValue(ctx, this_val);
}

// Buffer.compare(buf1, buf2) — lexicographic byte comparison, returns -1/0/1.
static JSValue js_buffer_compare(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) return JS_ThrowTypeError(ctx, "Buffer.compare requires two arguments");
  jsrt_str_t a, b;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &a)) ||
      JS_IsException(jsrt_typed_array_data(ctx, argv[1], &b))) {
    return JS_ThrowTypeError(ctx, "Buffer.compare arguments must be Buffer or TypedArray");
  }
  size_t n = a.length < b.length ? a.length : b.length;
  if (n > 0 && a.start && b.start) {
    int c = memcmp(a.start, b.start, n);
    if (c < 0) return JS_NewInt32(ctx, -1);
    if (c > 0) return JS_NewInt32(ctx, 1);
  }
  if (a.length < b.length) return JS_NewInt32(ctx, -1);
  if (a.length > b.length) return JS_NewInt32(ctx, 1);
  return JS_NewInt32(ctx, 0);
}

// ---------------------------------------------------------------------------
// Buffer.prototype numeric read/write family (C implementations replacing the
// per-call DataView wrappers in node_compat_js.h): one C call replaces a JS
// wrapper + bounds check + DataView construction + DataView access.
// Node semantics: RangeError ERR_OUT_OF_RANGE for out-of-range offsets and
// values, TypeError for invalid receivers/arguments. The compat-JS layer only
// installs its JS fallbacks when these are missing, so these C versions win.
// ---------------------------------------------------------------------------

static JSValue js_buffer_param_range_error(JSContext* ctx, const char* name, int64_t min, int64_t max, int64_t value) {
  JSValue err = JS_NewRangeError(ctx, "The value of \"%s\" is out of range. It must be an integer between %lld and %lld. Received %lld",
                                 name, (long long)min, (long long)max, (long long)value);
  if (JS_IsException(err))
    return err;
  JS_SetPropertyStr(ctx, err, "code", JS_NewString(ctx, "ERR_OUT_OF_RANGE"));
  return JS_Throw(ctx, err);
}

// Node boundsError(): a buffer smaller than the access width is
// ERR_BUFFER_OUT_OF_BOUNDS; a merely out-of-range offset is ERR_OUT_OF_RANGE.
static JSValue js_buffer_oob_error(JSContext* ctx, bool too_small, int64_t off, size_t maxv) {
  JSValue err;
  if (too_small)
    err = JS_NewRangeError(ctx, "Attempt to access memory outside buffer bounds");
  else
    err = JS_NewRangeError(ctx,
                           "The value of \"offset\" is out of range. It must be an integer between 0 and %lld. Received %lld",
                           (long long)maxv, (long long)off);
  if (JS_IsException(err))
    return err;
  JS_SetPropertyStr(ctx, err, "code", JS_NewString(ctx, too_small ? "ERR_BUFFER_OUT_OF_BOUNDS" : "ERR_OUT_OF_RANGE"));
  return JS_Throw(ctx, err);
}

// Bounds-check offset for a fixed-width access; throws like Node.
static JSValue js_buffer_rw_check(JSContext* ctx, size_t len, int64_t off, size_t need) {
  if (off < 0 || (uint64_t)off > len || (uint64_t)need > len - (uint64_t)off) {
    bool too_small = len < need;
    size_t maxv = need <= len ? len - need : 0;
    return js_buffer_oob_error(ctx, too_small, off, maxv);
  }
  return JS_UNDEFINED;
}

// Node: numeric offsets must be integers (NaN/3.5/Infinity -> ERR_OUT_OF_RANGE
// "an integer"). Non-number inputs fall back to ToNumber semantics, matching
// legacy Node behavior and keeping callers that pass string offsets working.
static int js_buffer_to_offset(JSContext* ctx, JSValueConst v, int64_t* out) {
  double d;
  if (!JS_IsNumber(v)) {
    JSValue err = JS_NewTypeError(ctx, "The \"offset\" argument must be of type number");
    if (JS_IsException(err))
      return -1;
    JS_SetPropertyStr(ctx, err, "code", JS_NewString(ctx, "ERR_INVALID_ARG_TYPE"));
    JS_Throw(ctx, err);
    return -1;
  }
  if (JS_ToFloat64(ctx, &d, v) < 0)
    return -1;
  if (isnan(d) || d != floor(d)) {
    JSValue err = JS_NewRangeError(ctx, "The value of \"offset\" is out of range. It must be an integer. Received %g", d);
    if (JS_IsException(err))
      return -1;
    JS_SetPropertyStr(ctx, err, "code", JS_NewString(ctx, "ERR_OUT_OF_RANGE"));
    JS_Throw(ctx, err);
    return -1;
  }
  *out = (int64_t)d;
  return 0;
}

// Shared 1/2/4-byte integer read. magic: bits 0-7 width, bit 8 LE, bit 9 signed.
static JSValue js_buffer_read_int(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int magic, JSValueConst* func_data) {
  (void)func_data;
  int width = magic & 0xFF;
  bool little = (magic & 0x100) != 0;
  bool signed_v = (magic & 0x200) != 0;
  jsrt_str_t b;
  if (JS_IsException(jsrt_typed_array_data(ctx, this_val, &b)))
    return JS_ThrowTypeError(ctx, "Receiver must be a Buffer or TypedArray");
  int64_t off = 0;
  if (argc > 0 && !JS_IsUndefined(argv[0]) && js_buffer_to_offset(ctx, argv[0], &off) < 0)
    return JS_EXCEPTION;
  if (JS_IsException(js_buffer_rw_check(ctx, b.length, off, (size_t)width)))
    return JS_EXCEPTION;
  const uint8_t* p = b.start + off;
  int64_t v;
  if (little) {
    v = width == 1 ? (int64_t)p[0]
                   : width == 2 ? (int64_t)(p[0] | ((uint32_t)p[1] << 8))
                                : (int64_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
  } else {
    v = width == 1 ? (int64_t)p[0]
                   : width == 2 ? (int64_t)(((uint32_t)p[0] << 8) | p[1])
                                : (int64_t)(((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3]);
  }
  if (signed_v) {
    if (width == 1)
      v = (int8_t)v;
    else if (width == 2)
      v = (int16_t)v;
    else
      v = (int32_t)v;
  }
  return JS_NewInt64(ctx, v);
}

// Shared 4/8-byte float read. magic: bit 0 double, bit 1 LE.
static JSValue js_buffer_read_float(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int magic, JSValueConst* func_data) {
  (void)func_data;
  int width = (magic & 1) ? 8 : 4;
  bool little = (magic & 2) != 0;
  jsrt_str_t b;
  if (JS_IsException(jsrt_typed_array_data(ctx, this_val, &b)))
    return JS_ThrowTypeError(ctx, "Receiver must be a Buffer or TypedArray");
  int64_t off = 0;
  if (argc > 0 && !JS_IsUndefined(argv[0]) && js_buffer_to_offset(ctx, argv[0], &off) < 0)
    return JS_EXCEPTION;
  if (JS_IsException(js_buffer_rw_check(ctx, b.length, off, (size_t)width)))
    return JS_EXCEPTION;
  const uint8_t* p = b.start + off;
  double v;
  if (width == 4) {
    uint32_t u = little ? (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24)
                        : ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
    float f;
    memcpy(&f, &u, sizeof(f));
    v = f;
  } else {
    uint64_t u = 0;
    for (int i = 0; i < 8; i++) {
      if (little)
        u |= (uint64_t)p[i] << (i * 8);
      else
        u = (u << 8) | p[i];
    }
    memcpy(&v, &u, sizeof(v));
  }
  return JS_NewFloat64(ctx, v);
}

// Shared 1/2/4-byte integer write. Node validates the value range.
static JSValue js_buffer_write_int(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int magic, JSValueConst* func_data) {
  (void)func_data;
  int width = magic & 0xFF;
  bool little = (magic & 0x100) != 0;
  bool signed_v = (magic & 0x200) != 0;
  size_t len;
  uint8_t* p = get_buffer_data(ctx, this_val, &len);
  if (!p)
    return JS_ThrowTypeError(ctx, "Receiver must be a Buffer or TypedArray");
  int64_t value = 0;
  if (argc > 0 && JS_ToInt64(ctx, &value, argv[0]) < 0)
    return JS_EXCEPTION;
  int64_t off = 0;
  if (argc > 1 && !JS_IsUndefined(argv[1]) && js_buffer_to_offset(ctx, argv[1], &off) < 0)
    return JS_EXCEPTION;
  if (JS_IsException(js_buffer_rw_check(ctx, len, off, (size_t)width)))
    return JS_EXCEPTION;
  int64_t min = signed_v ? -((int64_t)1 << (width * 8 - 1)) : 0;
  int64_t max = signed_v ? ((int64_t)1 << (width * 8 - 1)) - 1 : ((int64_t)1 << (width * 8)) - 1;
  if (value < min || value > max)
    return js_buffer_param_range_error(ctx, "value", min, max, value);
  p += off;
  uint64_t v = (uint64_t)value;
  for (int i = 0; i < width; i++)
    p[little ? i : width - 1 - i] = (uint8_t)(v >> (i * 8));
  return JS_NewInt64(ctx, off + width);
}

// Shared 4/8-byte float write. magic: bit 0 double, bit 1 LE.
static JSValue js_buffer_write_float(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int magic, JSValueConst* func_data) {
  (void)func_data;
  int width = (magic & 1) ? 8 : 4;
  bool little = (magic & 2) != 0;
  size_t len;
  uint8_t* p = get_buffer_data(ctx, this_val, &len);
  if (!p)
    return JS_ThrowTypeError(ctx, "Receiver must be a Buffer or TypedArray");
  double value = 0;
  if (argc > 0 && JS_ToFloat64(ctx, &value, argv[0]) < 0)
    return JS_EXCEPTION;
  int64_t off = 0;
  if (argc > 1 && !JS_IsUndefined(argv[1]) && js_buffer_to_offset(ctx, argv[1], &off) < 0)
    return JS_EXCEPTION;
  if (JS_IsException(js_buffer_rw_check(ctx, len, off, (size_t)width)))
    return JS_EXCEPTION;
  p += off;
  if (width == 4) {
    float f = (float)value;
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    if (little) {
      p[0] = (uint8_t)u;
      p[1] = (uint8_t)(u >> 8);
      p[2] = (uint8_t)(u >> 16);
      p[3] = (uint8_t)(u >> 24);
    } else {
      p[0] = (uint8_t)(u >> 24);
      p[1] = (uint8_t)(u >> 16);
      p[2] = (uint8_t)(u >> 8);
      p[3] = (uint8_t)u;
    }
  } else {
    uint64_t u;
    memcpy(&u, &value, sizeof(u));
    for (int i = 0; i < 8; i++)
      p[little ? i : 7 - i] = (uint8_t)(u >> (i * 8));
  }
  return JS_NewInt64(ctx, off + width);
}

// Variable-length (1..6 bytes) integer read. magic: bit 0 LE, bit 1 signed.
static JSValue js_buffer_read_var(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int magic, JSValueConst* func_data) {
  (void)func_data;
  bool little = (magic & 1) != 0;
  bool signed_v = (magic & 2) != 0;
  jsrt_str_t b;
  if (JS_IsException(jsrt_typed_array_data(ctx, this_val, &b)))
    return JS_ThrowTypeError(ctx, "Receiver must be a Buffer or TypedArray");
  int64_t off = 0;
  if (argc > 0 && !JS_IsUndefined(argv[0]) && js_buffer_to_offset(ctx, argv[0], &off) < 0)
    return JS_EXCEPTION;
  int64_t n = 1;
  if (argc > 1 && JS_ToInt64(ctx, &n, argv[1]) < 0)
    return JS_EXCEPTION;
  if (n < 1 || n > 6)
    return js_buffer_param_range_error(ctx, "byteLength", 1, 6, n);
  if (JS_IsException(js_buffer_rw_check(ctx, b.length, off, (size_t)n)))
    return JS_EXCEPTION;
  const uint8_t* p = b.start + off;
  uint64_t v = 0;
  for (int i = 0; i < n; i++)
    v = (v << 8) | (little ? p[n - 1 - i] : p[i]);
  if (signed_v && (v & ((uint64_t)1 << (n * 8 - 1))))
    v -= (uint64_t)1 << (n * 8);
  return JS_NewInt64(ctx, (int64_t)v);
}

// Variable-length (1..6 bytes) integer write. magic: bit 0 LE, bit 1 signed.
static JSValue js_buffer_write_var(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int magic, JSValueConst* func_data) {
  (void)func_data;
  bool little = (magic & 1) != 0;
  bool signed_v = (magic & 2) != 0;
  size_t len;
  uint8_t* base = get_buffer_data(ctx, this_val, &len);
  if (!base)
    return JS_ThrowTypeError(ctx, "Receiver must be a Buffer or TypedArray");
  int64_t value = 0;
  if (argc > 0 && JS_ToInt64(ctx, &value, argv[0]) < 0)
    return JS_EXCEPTION;
  int64_t off = 0;
  if (argc > 1 && !JS_IsUndefined(argv[1]) && js_buffer_to_offset(ctx, argv[1], &off) < 0)
    return JS_EXCEPTION;
  int64_t n = 1;
  if (argc > 2 && JS_ToInt64(ctx, &n, argv[2]) < 0)
    return JS_EXCEPTION;
  if (n < 1 || n > 6)
    return js_buffer_param_range_error(ctx, "byteLength", 1, 6, n);
  if (JS_IsException(js_buffer_rw_check(ctx, len, off, (size_t)n)))
    return JS_EXCEPTION;
  int64_t min = signed_v ? -((int64_t)1 << (n * 8 - 1)) : 0;
  int64_t max = signed_v ? ((int64_t)1 << (n * 8 - 1)) - 1 : ((int64_t)1 << (n * 8)) - 1;
  if (value < min || value > max)
    return js_buffer_param_range_error(ctx, "value", min, max, value);
  uint8_t* p = base + off;
  uint64_t v = (uint64_t)value;
  for (int i = 0; i < n; i++)
    p[little ? i : n - 1 - i] = (uint8_t)(v >> (i * 8));
  return JS_NewInt64(ctx, off + n);
}

// Buffer.prototype.equals(otherBuffer): memcmp via js_buffer_compare-style
// data extraction. Node requires a Buffer/TypedArray argument.
static JSValue js_buffer_proto_equals(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  jsrt_str_t a, b;
  if (JS_IsException(jsrt_typed_array_data(ctx, this_val, &a)) ||
      (argc < 1 || JS_IsException(jsrt_typed_array_data(ctx, argv[0], &b))))
    return JS_ThrowTypeError(ctx, "The \"otherBuffer\" argument must be a Buffer or TypedArray");
  if (a.length != b.length)
    return JS_NewBool(ctx, false);
  if (a.length == 0)
    return JS_NewBool(ctx, true);
  return JS_NewBool(ctx, memcmp(a.start, b.start, a.length) == 0);
}

// Buffer.prototype.compare(otherBuffer) — same relation as Buffer.compare
// with the receiver as first operand.
static JSValue js_buffer_proto_compare(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValueConst args[2] = {this_val, argc > 0 ? argv[0] : JS_UNDEFINED};
  return js_buffer_compare(ctx, JS_UNDEFINED, 2, args);
}

// swap32/swap64: reverse bytes within each 4/8-byte word, in place.
// magic: bit 0 selects 4-byte (0) vs 8-byte (1) words.
static JSValue js_buffer_swap_words(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int magic, JSValueConst* func_data) {
  (void)argc;
  (void)argv;
  (void)func_data;
  size_t width = (magic & 1) ? 8 : 4;
  size_t len;
  uint8_t* data = get_buffer_data(ctx, this_val, &len);
  if (!data)
    return JS_ThrowTypeError(ctx, "Receiver must be a Buffer or TypedArray");
  if (len % width != 0)
    return JS_ThrowRangeError(ctx, "Buffer size must be a multiple of %zu-bits", width * 8);
  for (size_t i = 0; i + width <= len; i += width) {
    for (size_t a = i, z = i + width - 1; a < z; a++, z--) {
      uint8_t t = data[a];
      data[a] = data[z];
      data[z] = t;
    }
  }
  return JS_DupValue(ctx, this_val);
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
      case BUFFER_ENC_UTF16LE: {
        size_t u16_len = 0;
        const uint16_t* u16 = JS_ToCStringLenUTF16(ctx, &u16_len, arg);
        if (!u16) { JS_FreeCString(ctx, str); return JS_EXCEPTION; }
        byte_length = u16_len * 2;
        JS_FreeCStringUTF16(ctx, u16);
        break;
      }
      default:
        byte_length = str_len;
        break;
    }

    JS_FreeCString(ctx, str);
    return JS_NewInt64(ctx, (int64_t)byte_length);
  }

  // Handle Buffer / TypedArray / DataView / ArrayBuffer / SAB uniformly.
  size_t buffer_size;
  if (get_buffer_data(ctx, arg, &buffer_size)) {
    return JS_NewInt64(ctx, buffer_size);
  }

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
    // Override indexOf/lastIndexOf to support string and Buffer arguments
    // (the engine's TypedArray versions only accept numbers).
    JS_SetPropertyStr(ctx, uint8_array_proto, "indexOf",
                      JS_NewCFunction(ctx, js_buffer_index_of, "indexOf", 3));
    JS_SetPropertyStr(ctx, uint8_array_proto, "lastIndexOf",
                      JS_NewCFunction(ctx, js_buffer_last_index_of, "lastIndexOf", 3));
    JS_SetPropertyStr(ctx, uint8_array_proto, "includes",
                      JS_NewCFunction(ctx, js_buffer_includes, "includes", 2));
    // Save native fill before shadowing it (non-string fills defer to it).
    if (JS_IsUndefined(js_buffer_native_fill)) {
      js_buffer_native_fill = JS_GetPropertyStr(ctx, uint8_array_proto, "fill");
    }
    JS_SetPropertyStr(ctx, uint8_array_proto, "fill",
                      JS_NewCFunction(ctx, js_buffer_fill, "fill", 3));
    JS_SetPropertyStr(ctx, uint8_array_proto, "swap16",
                      JS_NewCFunction(ctx, js_buffer_swap16, "swap16", 0));
    JS_SetPropertyStr(ctx, uint8_array_proto, "write",
                      JS_NewCFunction(ctx, js_buffer_write, "write", 4));
    // BigInt read/write (engine DataView returns Number, so implemented in C).
    JS_SetPropertyStr(ctx, uint8_array_proto, "readBigUInt64BE", JS_NewCFunction(ctx, js_buffer_read_big_u64be, "readBigUInt64BE", 1));
    JS_SetPropertyStr(ctx, uint8_array_proto, "readBigUInt64LE", JS_NewCFunction(ctx, js_buffer_read_big_u64le, "readBigUInt64LE", 1));
    JS_SetPropertyStr(ctx, uint8_array_proto, "readBigInt64BE", JS_NewCFunction(ctx, js_buffer_read_big_i64be, "readBigInt64BE", 1));
    JS_SetPropertyStr(ctx, uint8_array_proto, "readBigInt64LE", JS_NewCFunction(ctx, js_buffer_read_big_i64le, "readBigInt64LE", 1));
    JS_SetPropertyStr(ctx, uint8_array_proto, "writeBigUInt64BE", JS_NewCFunction(ctx, js_buffer_write_big_u64be, "writeBigUInt64BE", 2));
    JS_SetPropertyStr(ctx, uint8_array_proto, "writeBigUInt64LE", JS_NewCFunction(ctx, js_buffer_write_big_u64le, "writeBigUInt64LE", 2));
    JS_SetPropertyStr(ctx, uint8_array_proto, "writeBigInt64BE", JS_NewCFunction(ctx, js_buffer_write_big_i64be, "writeBigInt64BE", 2));
    JS_SetPropertyStr(ctx, uint8_array_proto, "writeBigInt64LE", JS_NewCFunction(ctx, js_buffer_write_big_i64le, "writeBigInt64LE", 2));
    // Add Buffer.prototype.copy - Node.js Buffer method for copying data between
    // buffers. Needed by many Node.js-compatible libraries (e.g. CNTV WASM proxy).
    JS_SetPropertyStr(ctx, uint8_array_proto, "copy",
                      JS_NewCFunction(ctx, js_buffer_copy, "copy", 4));

    // Node numeric read/write family: one C implementation per shape + magic id,
    // replacing the per-call DataView wrappers in node_compat_js.h (which only
    // installs its JS fallbacks when a property is not already a function).
    static const struct {
      const char* name;
      JSCFunctionData* fn;
      uint8_t len;
      int magic;
    } rw_table[] = {
      {"readInt8", js_buffer_read_int, 1, 1 | 0x200},
      {"readUInt8", js_buffer_read_int, 1, 1},
      {"readInt16LE", js_buffer_read_int, 1, 2 | 0x100 | 0x200},
      {"readInt16BE", js_buffer_read_int, 1, 2 | 0x200},
      {"readUInt16LE", js_buffer_read_int, 1, 2 | 0x100},
      {"readUInt16BE", js_buffer_read_int, 1, 2},
      {"readInt32LE", js_buffer_read_int, 1, 4 | 0x100 | 0x200},
      {"readInt32BE", js_buffer_read_int, 1, 4 | 0x200},
      {"readUInt32LE", js_buffer_read_int, 1, 4 | 0x100},
      {"readUInt32BE", js_buffer_read_int, 1, 4},
      {"readFloatLE", js_buffer_read_float, 1, 2},
      {"readFloatBE", js_buffer_read_float, 1, 0},
      {"readDoubleLE", js_buffer_read_float, 1, 3},
      {"readDoubleBE", js_buffer_read_float, 1, 1},
      {"writeInt8", js_buffer_write_int, 2, 1 | 0x200},
      {"writeUInt8", js_buffer_write_int, 2, 1},
      {"writeInt16LE", js_buffer_write_int, 2, 2 | 0x100 | 0x200},
      {"writeInt16BE", js_buffer_write_int, 2, 2 | 0x200},
      {"writeUInt16LE", js_buffer_write_int, 2, 2 | 0x100},
      {"writeUInt16BE", js_buffer_write_int, 2, 2},
      {"writeInt32LE", js_buffer_write_int, 2, 4 | 0x100 | 0x200},
      {"writeInt32BE", js_buffer_write_int, 2, 4 | 0x200},
      {"writeUInt32LE", js_buffer_write_int, 2, 4 | 0x100},
      {"writeUInt32BE", js_buffer_write_int, 2, 4},
      {"writeFloatLE", js_buffer_write_float, 2, 2},
      {"writeFloatBE", js_buffer_write_float, 2, 0},
      {"writeDoubleLE", js_buffer_write_float, 2, 3},
      {"writeDoubleBE", js_buffer_write_float, 2, 1},
      {"readUIntLE", js_buffer_read_var, 2, 1},
      {"readUIntBE", js_buffer_read_var, 2, 0},
      {"readIntLE", js_buffer_read_var, 2, 3},
      {"readIntBE", js_buffer_read_var, 2, 2},
      {"writeUIntLE", js_buffer_write_var, 3, 1},
      {"writeUIntBE", js_buffer_write_var, 3, 0},
      {"writeIntLE", js_buffer_write_var, 3, 3},
      {"writeIntBE", js_buffer_write_var, 3, 2},
    };
    for (size_t rwi = 0; rwi < sizeof(rw_table) / sizeof(rw_table[0]); rwi++) {
      JS_SetPropertyStr(ctx, uint8_array_proto, rw_table[rwi].name,
                        JS_NewCFunctionData2(ctx, rw_table[rwi].fn, rw_table[rwi].name,
                                             rw_table[rwi].len, rw_table[rwi].magic, 0, NULL));
    }
    // equals/compare: memcmp fast paths (were byte-wise JS loops); the compat
    // layer only fills them in when missing.
    JS_SetPropertyStr(ctx, uint8_array_proto, "equals",
                      JS_NewCFunction(ctx, js_buffer_proto_equals, "equals", 1));
    JS_SetPropertyStr(ctx, uint8_array_proto, "compare",
                      JS_NewCFunction(ctx, js_buffer_proto_compare, "compare", 1));
    JS_SetPropertyStr(ctx, uint8_array_proto, "swap32",
                      JS_NewCFunctionData2(ctx, js_buffer_swap_words, "swap32", 0, 0, 0, NULL));
    JS_SetPropertyStr(ctx, uint8_array_proto, "swap64",
                      JS_NewCFunctionData2(ctx, js_buffer_swap_words, "swap64", 0, 1, 0, NULL));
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
  // allocUnsafeSlow bypasses the allocation pool; jsrt has no pool, so it is
  // semantically identical to allocUnsafe (both return uninitialized memory).
  JS_SetPropertyStr(ctx, Buffer, "allocUnsafeSlow", JS_NewCFunction(ctx, js_buffer_alloc_unsafe, "allocUnsafeSlow", 1));
  JS_SetPropertyStr(ctx, Buffer, "from", JS_NewCFunction(ctx, js_buffer_from, "from", 2));
  JS_SetPropertyStr(ctx, Buffer, "isBuffer", JS_NewCFunction(ctx, js_buffer_is_buffer, "isBuffer", 1));
  JS_SetPropertyStr(ctx, Buffer, "concat", JS_NewCFunction(ctx, js_buffer_concat, "concat", 2));
  JS_SetPropertyStr(ctx, Buffer, "byteLength", JS_NewCFunction(ctx, js_buffer_byte_length, "byteLength", 2));
  JS_SetPropertyStr(ctx, Buffer, "compare", JS_NewCFunction(ctx, js_buffer_compare, "compare", 2));
  JS_SetPropertyStr(ctx, Buffer, "isEncoding", JS_NewCFunction(ctx, js_buffer_is_encoding, "isEncoding", 1));

  // Export Buffer as both named and default export for CommonJS
  JS_SetPropertyStr(ctx, buffer_obj, "Buffer", JS_DupValue(ctx, Buffer));
  // Also export static methods at module level (Node.js compatibility)
  JS_SetPropertyStr(ctx, buffer_obj, "isBuffer", JS_DupValue(ctx, JS_GetPropertyStr(ctx, Buffer, "isBuffer")));
  JS_SetPropertyStr(ctx, buffer_obj, "concat", JS_DupValue(ctx, JS_GetPropertyStr(ctx, Buffer, "concat")));
  JS_SetPropertyStr(ctx, buffer_obj, "alloc", JS_DupValue(ctx, JS_GetPropertyStr(ctx, Buffer, "alloc")));
  JS_SetPropertyStr(ctx, buffer_obj, "allocUnsafe", JS_DupValue(ctx, JS_GetPropertyStr(ctx, Buffer, "allocUnsafe")));
  JS_SetPropertyStr(ctx, buffer_obj, "allocUnsafeSlow", JS_DupValue(ctx, JS_GetPropertyStr(ctx, Buffer, "allocUnsafeSlow")));
  JS_SetPropertyStr(ctx, buffer_obj, "from", JS_DupValue(ctx, JS_GetPropertyStr(ctx, Buffer, "from")));
  JS_SetPropertyStr(ctx, buffer_obj, "byteLength", JS_DupValue(ctx, JS_GetPropertyStr(ctx, Buffer, "byteLength")));
  JS_SetPropertyStr(ctx, buffer_obj, "compare", JS_DupValue(ctx, JS_GetPropertyStr(ctx, Buffer, "compare")));
  JS_SetPropertyStr(ctx, buffer_obj, "isEncoding", JS_DupValue(ctx, JS_GetPropertyStr(ctx, Buffer, "isEncoding")));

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
  // Node: resolveObjectURL(id) returns the Blob for a registered 'blob:nodedata:*'
  // URL, or undefined. jsrt has no Blob URL registry, so always undefined —
  // importantly NOT a boolean (the previous is_buffer binding returned bool).
  JS_SetPropertyStr(ctx, buffer_obj, "resolveObjectURL",
                    JS_NewCFunction(ctx, js_buffer_resolve_object_url, "resolveObjectURL", 1));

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
