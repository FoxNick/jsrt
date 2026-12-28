#include "base64.h"

#include <quickjs.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../util/debug.h"
#include "../util/jsutils.h"

// Standard Base64 encoding table
static const char base64_encode_table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

// Base64 decoding table - maps ASCII to 6-bit values, 255 for invalid chars
static const uint8_t base64_decode_table[256] = {255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
                                                 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
                                                 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
                                                 255, 62,  255, 255, 255, 63,  52,  53,  54,  55,  56,  57,  58,  59,
                                                 60,  61,  255, 255, 255, 254, 255, 255,  // 254 = padding
                                                 255, 0,   1,   2,   3,   4,   5,   6,   7,   8,   9,   10,  11,  12,
                                                 13,  14,  15,  16,  17,  18,  19,  20,  21,  22,  23,  24,  25,  255,
                                                 255, 255, 255, 255, 255, 26,  27,  28,  29,  30,  31,  32,  33,  34,
                                                 35,  36,  37,  38,  39,  40,  41,  42,  43,  44,  45,  46,  47,  48,
                                                 49,  50,  51,  255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
                                                 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
                                                 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
                                                 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
                                                 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
                                                 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
                                                 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
                                                 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
                                                 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
                                                 255, 255, 255, 255, 255, 255, 255, 255, 255, 255};

// btoa implementation - encodes a string (or Buffer/TypedArray) to Base64
static JSValue JSRT_btoa(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "btoa requires 1 argument");
  }

  /*
   * WHATWG's btoa() encodes a *byte string*: every code point must fit in
   * one byte (<= 0xFF) and is taken as that byte's value.
   *
   * Extracting the UTF-8 bytes of the string (the previous behaviour) made
   * btoa('\u00e9') return "w6k=" (the UTF-8 bytes C3 A9) instead of the
   * Latin-1 byte "6Q==", and it silently accepted code points that cannot be
   * represented in a byte string at all (e.g. an emoji).
   */
  jsrt_bytes_t bytes;
  bool bytes_owned = false;
  if (JS_IsString(argv[0])) {
    // Latin-1 extraction: one byte per UTF-16 code unit.
    size_t len = 0;
    const uint16_t* str = JS_ToCStringLenUTF16(ctx, &len, argv[0]);
    if (!str) {
      return JS_EXCEPTION;
    }
    uint8_t* buf = malloc(len > 0 ? len : 1);
    if (!buf) {
      JS_FreeCString(ctx, (const char*)str);
      return JS_ThrowOutOfMemory(ctx);
    }
    for (size_t i = 0; i < len; i++) {
      uint16_t cu = str[i];
      if (cu > 0xFF) {
        free(buf);
        JS_FreeCString(ctx, (const char*)str);
        return JS_ThrowDOMException(ctx, "InvalidCharacterError",
                                   "The string to be encoded contains characters outside of the Latin1 range");
      }
      buf[i] = (uint8_t)cu;
    }
    JS_FreeCString(ctx, (const char*)str);
    bytes.start = buf;
    bytes.length = len;
    bytes_owned = true;
  } else {
    // TypedArray / DataView / ArrayBuffer: raw bytes.
    if (jsrt_to_bytes(ctx, &bytes, argv[0]) != 0 || bytes.start == NULL) {
      return JS_EXCEPTION;
    }
  }

  size_t byte_len = bytes.length;

  // Now encode the bytes to Base64
  size_t output_len = 4 * ((byte_len + 2) / 3);
  char* output = malloc(output_len + 1);
  if (!output) {
    if (bytes_owned) {
      free((void*)bytes.start);
    } else {
      jsrt_bytes_free(ctx, &bytes);
    }
    return JS_ThrowOutOfMemory(ctx);
  }

  size_t j = 0;
  for (size_t i = 0; i < byte_len; i += 3) {
    uint32_t octet_a = i < byte_len ? bytes.start[i] : 0;
    uint32_t octet_b = i + 1 < byte_len ? bytes.start[i + 1] : 0;
    uint32_t octet_c = i + 2 < byte_len ? bytes.start[i + 2] : 0;

    uint32_t triple = (octet_a << 16) + (octet_b << 8) + octet_c;

    output[j++] = base64_encode_table[(triple >> 18) & 63];
    output[j++] = base64_encode_table[(triple >> 12) & 63];
    output[j++] = i + 1 < byte_len ? base64_encode_table[(triple >> 6) & 63] : '=';
    output[j++] = i + 2 < byte_len ? base64_encode_table[triple & 63] : '=';
  }

  output[output_len] = '\0';
  if (bytes_owned) {
    free((void*)bytes.start);
  } else {
    jsrt_bytes_free(ctx, &bytes);
  }

  JSValue result = JS_NewString(ctx, output);
  free(output);
  return result;
}

// atob implementation - decodes a Base64 string
static JSValue JSRT_atob(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "atob requires 1 argument");
  }

  // atob spec only accepts strings, but we use JS_ToCStringLen (rather than
  // JS_ToCString + strlen) so that embedded NUL bytes are preserved instead
  // of being truncated by strlen.
  size_t input_total_len = 0;
  const char* input_str = JS_ToCStringLen(ctx, &input_total_len, argv[0]);
  if (!input_str) {
    return JS_EXCEPTION;
  }

  // Trim whitespace from input (HTML5 spec requirement)
  const char* start = input_str;
  const char* end = input_str + input_total_len;

  // Skip leading whitespace
  while (start < end && (*start == ' ' || *start == '\t' || *start == '\n' || *start == '\r' || *start == '\f')) {
    start++;
  }

  // Skip trailing whitespace
  while (end > start && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\n' || end[-1] == '\r' || end[-1] == '\f')) {
    end--;
  }

  size_t input_len = end - start;

  // Create a trimmed copy of the string
  char* trimmed_input = malloc(input_len + 1);
  if (!trimmed_input) {
    JS_FreeCString(ctx, input_str);
    return JS_ThrowOutOfMemory(ctx);
  }
  memcpy(trimmed_input, start, input_len);
  trimmed_input[input_len] = '\0';

  // Base64 requires input length to be multiple of 4
  // We only add implicit padding if there's NO explicit padding
  // If there's explicit padding, it must be correct
  bool has_explicit_padding = false;
  for (size_t i = 0; i < input_len; i++) {
    if (trimmed_input[i] == '=') {
      has_explicit_padding = true;
      break;
    }
  }

  size_t padded_len = input_len;
  char* padded_input = trimmed_input;

  if (input_len % 4 != 0) {
    if (has_explicit_padding) {
      // Explicit padding but wrong length - this should be an error
      JS_FreeCString(ctx, input_str);
      free(trimmed_input);
      return JS_ThrowTypeError(ctx, "The string to be decoded is not correctly encoded.");
    }

    // Only add implicit padding if no explicit padding
    padded_len = ((input_len + 3) / 4) * 4;  // Round up to next multiple of 4
    padded_input = malloc(padded_len + 1);
    if (!padded_input) {
      JS_FreeCString(ctx, input_str);
      free(trimmed_input);
      return JS_ThrowOutOfMemory(ctx);
    }

    // Copy original and add padding
    memcpy(padded_input, trimmed_input, input_len);
    for (size_t i = input_len; i < padded_len; i++) {
      padded_input[i] = '=';
    }
    padded_input[padded_len] = '\0';

    // Update our working variables
    input_len = padded_len;
    free(trimmed_input);
    trimmed_input = padded_input;
  }

  // Validate padding - must be correct amount and in correct positions
  size_t padding_count = 0;
  size_t first_padding_pos = input_len;  // Position of first padding character

  for (size_t i = 0; i < input_len; i++) {
    if (trimmed_input[i] == '=') {
      if (padding_count == 0) {
        first_padding_pos = i;
      }
      padding_count++;
    } else if (padding_count > 0) {
      // Non-padding character after padding started
      JS_FreeCString(ctx, input_str);
      free(trimmed_input);
      return JS_ThrowTypeError(ctx, "The string to be decoded is not correctly encoded.");
    }
  }

  // Check if padding is at the end
  if (padding_count > 0 && first_padding_pos + padding_count != input_len) {
    JS_FreeCString(ctx, input_str);
    free(trimmed_input);
    return JS_ThrowTypeError(ctx, "The string to be decoded is not correctly encoded.");
  }

  // Check padding correctness based on data length
  size_t data_chars = input_len - padding_count;

  // Valid combinations:
  // 4 data chars, 0 padding (4 total)
  // 3 data chars, 1 padding (4 total)
  // 2 data chars, 2 padding (4 total)
  // 1 data char is never valid (would need 3 padding, but that's not allowed)
  // 0 data chars is never valid

  // Special case: empty string is valid
  if (input_len == 0) {
    JS_FreeCString(ctx, input_str);
    free(trimmed_input);
    return JS_NewString(ctx, "");
  }

  if (padding_count >= 3 || data_chars == 1) {
    JS_FreeCString(ctx, input_str);
    free(trimmed_input);
    return JS_ThrowTypeError(ctx, "The string to be decoded is not correctly encoded.");
  }

  // Additionally, check the correct padding for data length
  if ((data_chars == 2 && padding_count != 2) || (data_chars == 3 && padding_count != 1)) {
    JS_FreeCString(ctx, input_str);
    free(trimmed_input);
    return JS_ThrowTypeError(ctx, "The string to be decoded is not correctly encoded.");
  }

  // Calculate output length
  size_t output_len = input_len / 4 * 3;
  if (input_len >= 1 && trimmed_input[input_len - 1] == '=')
    output_len--;
  if (input_len >= 2 && trimmed_input[input_len - 2] == '=')
    output_len--;

  unsigned char* output = malloc(output_len + 1);
  if (!output) {
    JS_FreeCString(ctx, input_str);
    free(trimmed_input);
    return JS_ThrowOutOfMemory(ctx);
  }

  size_t j = 0;
  for (size_t i = 0; i < input_len; i += 4) {
    uint8_t sextet_a = base64_decode_table[(unsigned char)trimmed_input[i]];
    uint8_t sextet_b = base64_decode_table[(unsigned char)trimmed_input[i + 1]];
    uint8_t sextet_c = base64_decode_table[(unsigned char)trimmed_input[i + 2]];
    uint8_t sextet_d = base64_decode_table[(unsigned char)trimmed_input[i + 3]];

    // Check for invalid characters
    if (sextet_a == 255 || sextet_b == 255 || (sextet_c == 255 && trimmed_input[i + 2] != '=') ||
        (sextet_d == 255 && trimmed_input[i + 3] != '=')) {
      JS_FreeCString(ctx, input_str);
      free(trimmed_input);
      free(output);
      return JS_ThrowTypeError(ctx, "The string to be decoded contains invalid characters.");
    }

    // Handle padding
    if (trimmed_input[i + 2] == '=')
      sextet_c = 0;
    if (trimmed_input[i + 3] == '=')
      sextet_d = 0;

    uint32_t triple = (sextet_a << 18) + (sextet_b << 12) + (sextet_c << 6) + sextet_d;

    if (j < output_len)
      output[j++] = (triple >> 16) & 255;
    if (j < output_len)
      output[j++] = (triple >> 8) & 255;
    if (j < output_len)
      output[j++] = triple & 255;
  }

  output[output_len] = '\0';
  JS_FreeCString(ctx, input_str);
  free(trimmed_input);

  // Convert binary output to JavaScript string where each byte (0-255) becomes
  // a Unicode code point (matching browser atob behavior).
  // JS_NewStringLen treats input as UTF-8, so bytes 0x80-0xFF would be
  // misinterpreted as multi-byte UTF-8 sequences and corrupted. To fix this,
  // we encode each byte as valid UTF-8:
  //   0x00-0x7F → 1 byte (identity)
  //   0x80-0xFF → 2 bytes (0xC2/0xC3 prefix + 0x80-0xBF continuation)
  // After JS_NewStringLen parses this UTF-8, charCodeAt() returns the original
  // byte values 0-255, which is exactly what atob() should produce.
  // This replaces the previous String.fromCharCode.apply(null, array) approach
  // which had a 65534 argument limit in QuickJS (broke large base64 decoding,
  // e.g. Emscripten WASM binaries).
  size_t utf8_max_len = output_len * 2;  // worst case: every byte is 0x80-0xFF
  unsigned char* utf8_buf = malloc(utf8_max_len + 1);
  if (!utf8_buf) {
    free(output);
    return JS_ThrowOutOfMemory(ctx);
  }
  size_t utf8_len = 0;
  for (size_t i = 0; i < output_len; i++) {
    unsigned char b = output[i];
    if (b < 0x80) {
      utf8_buf[utf8_len++] = b;
    } else {
      utf8_buf[utf8_len++] = 0xC0 | (b >> 6);    // 0xC2 or 0xC3
      utf8_buf[utf8_len++] = 0x80 | (b & 0x3F);  // 0x80-0xBF
    }
  }
  utf8_buf[utf8_len] = '\0';
  free(output);

  JSValue result = JS_NewStringLen(ctx, (const char*)utf8_buf, utf8_len);
  free(utf8_buf);

  return result;
}

// Setup Base64 global functions
void JSRT_RuntimeSetupStdBase64(JSRT_Runtime* rt) {
  JS_SetPropertyStr(rt->ctx, rt->global, "btoa", JS_NewCFunction(rt->ctx, JSRT_btoa, "btoa", 1));
  JS_SetPropertyStr(rt->ctx, rt->global, "atob", JS_NewCFunction(rt->ctx, JSRT_atob, "atob", 1));
}