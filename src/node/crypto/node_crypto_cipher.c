#include "node_crypto_internal.h"
#include "../../util/jsutils.h"
#include <ctype.h>

//==============================================================================
// Cipher Class Implementation (Node.js createCipheriv/createDecipheriv API)
// Uses OpenSSL EVP streaming API directly for true streaming support
//==============================================================================

__thread JSClassID js_node_cipher_class_id;

static void js_node_cipher_finalizer(JSRuntime* rt, JSValue val) {
  JSNodeCipher* cipher = JS_GetOpaque(val, js_node_cipher_class_id);
  if (cipher) {
    if (cipher->evp_ctx && cipher->openssl_funcs) {
      cipher->openssl_funcs->EVP_CIPHER_CTX_free(cipher->evp_ctx);
    }
    if (cipher->key_data) {
      js_free_rt(rt, cipher->key_data);
    }
    if (cipher->iv_data) {
      js_free_rt(rt, cipher->iv_data);
    }
    if (cipher->aad_data) {
      js_free_rt(rt, cipher->aad_data);
    }
    js_free_rt(rt, cipher);
  }
}

static JSClassDef js_node_cipher_class = {
    "Cipher",
    .finalizer = js_node_cipher_finalizer,
};

//==============================================================================
// Encoding helper functions for cipher input/output conversion
//==============================================================================

// Convert a hex character to its numeric value, or -1 if invalid.
static int js_node_hex_char_to_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Decode a hex string to bytes. Returns malloc'd buffer (caller frees with free()).
// Returns NULL on error. *out_len set to buffer length.
static uint8_t* js_node_hex_decode(const char* str, size_t str_len, size_t* out_len) {
  const char* start = str;
  const char* end = str + str_len;
  while (start < end && isspace((unsigned char)*start)) start++;
  while (end > start && isspace((unsigned char)*(end - 1))) end--;

  size_t trimmed_len = (size_t)(end - start);
  if (trimmed_len % 2 != 0) return NULL;

  size_t buf_len = trimmed_len / 2;
  uint8_t* buf = (uint8_t*)malloc(buf_len > 0 ? buf_len : 1);
  if (!buf) return NULL;

  for (size_t i = 0; i < buf_len; i++) {
    int hi = js_node_hex_char_to_val(start[i * 2]);
    int lo = js_node_hex_char_to_val(start[i * 2 + 1]);
    if (hi < 0 || lo < 0) {
      free(buf);
      return NULL;
    }
    buf[i] = (uint8_t)((hi << 4) | lo);
  }

  *out_len = buf_len;
  return buf;
}

// Convert a base64/base64url character to its 6-bit value, or -1 if invalid.
static int js_node_b64_char_to_val(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  if (c == '-') return 62;  // base64url
  if (c == '_') return 63;  // base64url
  return -1;
}

// Decode a base64/base64url string to bytes. Returns malloc'd buffer (caller frees).
// Returns NULL on error. *out_len set to buffer length.
static uint8_t* js_node_base64_decode(const char* str, size_t str_len, size_t* out_len) {
  // First pass: count valid (non-whitespace, non-padding) chars and padding chars
  size_t valid = 0;
  int pad = 0;
  for (size_t i = 0; i < str_len; i++) {
    char c = str[i];
    if (isspace((unsigned char)c)) continue;
    if (c == '=') {
      pad++;
      continue;
    }
    if (js_node_b64_char_to_val(c) < 0) return NULL;
    if (pad) return NULL;  // data after padding is invalid
    valid++;
  }

  if (valid == 0) {
    *out_len = 0;
    return (uint8_t*)malloc(1);  // non-NULL empty buffer
  }

  // Determine output length
  size_t buf_len;
  int rem = (int)(valid % 4);
  if (rem == 0) {
    buf_len = (valid / 4) * 3;
    if (pad == 1)
      buf_len -= 1;
    else if (pad == 2)
      buf_len -= 2;
    else if (pad > 2)
      return NULL;
  } else if (rem == 2) {
    buf_len = (valid / 4) * 3 + 1;
  } else if (rem == 3) {
    buf_len = (valid / 4) * 3 + 2;
  } else {
    return NULL;  // rem == 1 is invalid
  }

  uint8_t* buf = (uint8_t*)malloc(buf_len > 0 ? buf_len : 1);
  if (!buf) return NULL;

  size_t j = 0;
  uint32_t quad = 0;
  int quad_count = 0;
  for (size_t i = 0; i < str_len; i++) {
    char c = str[i];
    if (isspace((unsigned char)c) || c == '=') continue;
    int v = js_node_b64_char_to_val(c);
    quad = (quad << 6) | (uint32_t)v;
    quad_count++;
    if (quad_count == 4) {
      buf[j++] = (uint8_t)((quad >> 16) & 0xFF);
      buf[j++] = (uint8_t)((quad >> 8) & 0xFF);
      buf[j++] = (uint8_t)(quad & 0xFF);
      quad = 0;
      quad_count = 0;
    }
  }

  // Handle trailing partial group
  if (quad_count == 2) {
    quad <<= 12;
    buf[j++] = (uint8_t)((quad >> 16) & 0xFF);
  } else if (quad_count == 3) {
    quad <<= 6;
    buf[j++] = (uint8_t)((quad >> 16) & 0xFF);
    buf[j++] = (uint8_t)((quad >> 8) & 0xFF);
  }

  *out_len = buf_len;
  return buf;
}

// Decode a UTF-8 C string into single-byte values (for latin1/binary/ascii input).
// Each Unicode code point is masked to a single byte: 0xFF for latin1/binary,
// 0x7F for ascii. Returns malloc'd buffer (caller frees), or NULL on error.
static uint8_t* js_node_utf8_to_single_bytes(const char* str, size_t str_len, size_t* out_len, bool ascii_mode) {
  uint8_t* buf = (uint8_t*)malloc(str_len > 0 ? str_len : 1);
  if (!buf) return NULL;

  size_t j = 0;
  size_t i = 0;
  while (i < str_len) {
    uint32_t cp;
    uint8_t c = (uint8_t)str[i];
    if (c < 0x80) {
      cp = c;
      i += 1;
    } else if ((c & 0xE0) == 0xC0) {
      if (i + 1 >= str_len) {
        free(buf);
        return NULL;
      }
      cp = ((uint32_t)(c & 0x1F) << 6) | (uint32_t)((uint8_t)str[i + 1] & 0x3F);
      i += 2;
    } else if ((c & 0xF0) == 0xE0) {
      if (i + 2 >= str_len) {
        free(buf);
        return NULL;
      }
      cp = ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)((uint8_t)str[i + 1] & 0x3F) << 6) |
           (uint32_t)((uint8_t)str[i + 2] & 0x3F);
      i += 3;
    } else if ((c & 0xF8) == 0xF0) {
      if (i + 3 >= str_len) {
        free(buf);
        return NULL;
      }
      cp = ((uint32_t)(c & 0x07) << 18) | ((uint32_t)((uint8_t)str[i + 1] & 0x3F) << 12) |
           ((uint32_t)((uint8_t)str[i + 2] & 0x3F) << 6) | (uint32_t)((uint8_t)str[i + 3] & 0x3F);
      i += 4;
    } else {
      free(buf);
      return NULL;
    }
    buf[j++] = ascii_mode ? (uint8_t)(cp & 0x7F) : (uint8_t)(cp & 0xFF);
  }

  *out_len = j;
  return buf;
}

// Build a JS string from bytes where each byte (0-255) becomes a Unicode code
// point (latin1/binary output encoding). Each code point is UTF-8 encoded.
static JSValue js_node_bytes_to_latin1_string(JSContext* ctx, const uint8_t* data, size_t len) {
  // Calculate UTF-8 size needed
  size_t utf8_len = 0;
  for (size_t i = 0; i < len; i++) {
    utf8_len += (data[i] < 0x80) ? 1 : 2;
  }
  uint8_t* buf = (uint8_t*)js_malloc(ctx, utf8_len > 0 ? utf8_len : 1);
  if (!buf) {
    return JS_ThrowOutOfMemory(ctx);
  }
  size_t j = 0;
  for (size_t i = 0; i < len; i++) {
    if (data[i] < 0x80) {
      buf[j++] = data[i];
    } else {
      buf[j++] = (uint8_t)(0xC0 | (data[i] >> 6));
      buf[j++] = (uint8_t)(0x80 | (data[i] & 0x3F));
    }
  }
  JSValue result = JS_NewStringLen(ctx, (const char*)buf, utf8_len);
  js_free(ctx, buf);
  return result;
}

// Build a JS string from bytes where each byte is masked to 7 bits (ascii output).
static JSValue js_node_bytes_to_ascii_string(JSContext* ctx, const uint8_t* data, size_t len) {
  char* buf = (char*)js_malloc(ctx, len > 0 ? len : 1);
  if (!buf) {
    return JS_ThrowOutOfMemory(ctx);
  }
  for (size_t i = 0; i < len; i++) {
    buf[i] = (char)(data[i] & 0x7F);
  }
  JSValue result = JS_NewStringLen(ctx, buf, len);
  js_free(ctx, buf);
  return result;
}

// Convert a JS string to bytes based on the given encoding.
// On success: *out_data is malloc'd (caller frees with free()), *out_len set, returns true.
// On error: throws JS exception, returns false.
static bool js_node_cipher_string_to_bytes(JSContext* ctx, JSValueConst str_val, const char* encoding,
                                           uint8_t** out_data, size_t* out_len) {
  size_t utf8_len = 0;
  const char* str = JS_ToCStringLen(ctx, &utf8_len, str_val);
  if (!str) {
    JS_ThrowTypeError(ctx, "Failed to convert string argument");
    return false;
  }

  uint8_t* buf = NULL;
  size_t buf_len = 0;

  if (encoding == NULL || strcmp(encoding, "utf8") == 0 || strcmp(encoding, "utf-8") == 0) {
    // JS_ToCStringLen already returns UTF-8 bytes
    buf = (uint8_t*)malloc(utf8_len > 0 ? utf8_len : 1);
    if (!buf) {
      JS_FreeCString(ctx, str);
      JS_ThrowOutOfMemory(ctx);
      return false;
    }
    memcpy(buf, str, utf8_len);
    buf_len = utf8_len;
  } else if (strcmp(encoding, "hex") == 0) {
    buf = js_node_hex_decode(str, utf8_len, &buf_len);
    if (!buf) {
      JS_FreeCString(ctx, str);
      JS_ThrowTypeError(ctx, "Invalid hex string");
      return false;
    }
  } else if (strcmp(encoding, "base64") == 0 || strcmp(encoding, "base64url") == 0) {
    buf = js_node_base64_decode(str, utf8_len, &buf_len);
    if (!buf) {
      JS_FreeCString(ctx, str);
      JS_ThrowTypeError(ctx, "Invalid base64 string");
      return false;
    }
  } else if (strcmp(encoding, "latin1") == 0 || strcmp(encoding, "binary") == 0) {
    buf = js_node_utf8_to_single_bytes(str, utf8_len, &buf_len, false);
    if (!buf) {
      JS_FreeCString(ctx, str);
      JS_ThrowTypeError(ctx, "Invalid string for latin1/binary encoding");
      return false;
    }
  } else if (strcmp(encoding, "ascii") == 0) {
    buf = js_node_utf8_to_single_bytes(str, utf8_len, &buf_len, true);
    if (!buf) {
      JS_FreeCString(ctx, str);
      JS_ThrowTypeError(ctx, "Invalid string for ascii encoding");
      return false;
    }
  } else {
    JS_FreeCString(ctx, str);
    JS_ThrowTypeError(ctx, "Unsupported input encoding: %s", encoding);
    return false;
  }

  JS_FreeCString(ctx, str);
  *out_data = buf;
  *out_len = buf_len;
  return true;
}

// Encode output bytes to a JSValue based on the output encoding.
// If encoding is NULL or "buffer", returns a Uint8Array (Buffer).
// For "utf8" encoding, incomplete trailing multi-byte sequences are buffered in
// cipher->pending_output across update() calls; when flush is true (final call),
// all buffered bytes are emitted.
static JSValue js_node_cipher_encode_output(JSContext* ctx, JSNodeCipher* cipher, const uint8_t* data,
                                            size_t len, const char* encoding, bool flush) {
  if (encoding == NULL || strcmp(encoding, "buffer") == 0) {
    // Return as Buffer (Uint8Array)
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue array_buffer = JS_NewArrayBufferCopy(ctx, data, len);
    JSValue uint8_array_ctor = JS_GetPropertyStr(ctx, global, "Uint8Array");
    JSValue result = JS_CallConstructor(ctx, uint8_array_ctor, 1, &array_buffer);
    JS_FreeValue(ctx, uint8_array_ctor);
    JS_FreeValue(ctx, array_buffer);
    JS_FreeValue(ctx, global);
    return result;
  }

  if (strcmp(encoding, "hex") == 0) {
    char* hex = (char*)js_malloc(ctx, len * 2 + 1);
    if (!hex) {
      return JS_ThrowOutOfMemory(ctx);
    }
    for (size_t i = 0; i < len; i++) {
      sprintf(hex + i * 2, "%02x", data[i]);
    }
    hex[len * 2] = '\0';
    JSValue result = JS_NewString(ctx, hex);
    js_free(ctx, hex);
    return result;
  }

  if (strcmp(encoding, "base64") == 0) {
    char* base64_str = node_crypto_base64_encode(data, len);
    if (!base64_str) {
      return JS_ThrowOutOfMemory(ctx);
    }
    JSValue result = JS_NewString(ctx, base64_str);
    free(base64_str);
    return result;
  }

  if (strcmp(encoding, "base64url") == 0) {
    char* base64_str = node_crypto_base64_encode(data, len);
    if (!base64_str) {
      return JS_ThrowOutOfMemory(ctx);
    }
    // Convert base64 to base64url: '+' -> '-', '/' -> '_', strip trailing '='
    size_t slen = strlen(base64_str);
    size_t url_len = 0;
    for (size_t i = 0; i < slen; i++) {
      if (base64_str[i] == '+') {
        base64_str[url_len++] = '-';
      } else if (base64_str[i] == '/') {
        base64_str[url_len++] = '_';
      } else if (base64_str[i] == '=') {
        break;
      } else {
        base64_str[url_len++] = base64_str[i];
      }
    }
    base64_str[url_len] = '\0';
    JSValue result = JS_NewString(ctx, base64_str);
    free(base64_str);
    return result;
  }

  if (strcmp(encoding, "utf8") == 0 || strcmp(encoding, "utf-8") == 0) {
    // Combine any pending bytes from a previous update() with the new data so
    // that multi-byte UTF-8 characters split across block boundaries are not
    // truncated into replacement characters.
    size_t total = cipher->pending_output_len + len;
    uint8_t* combined = (uint8_t*)js_malloc(ctx, total > 0 ? total : 1);
    if (!combined) {
      return JS_ThrowOutOfMemory(ctx);
    }
    if (cipher->pending_output_len > 0) {
      memcpy(combined, cipher->pending_output, cipher->pending_output_len);
    }
    memcpy(combined + cipher->pending_output_len, data, len);

    // Determine the boundary of the last complete UTF-8 character.
    size_t complete_len = total;
    size_t new_pending = 0;
    if (!flush && total > 0) {
      size_t lookback = total >= 4 ? 4 : total;
      for (size_t k = 1; k <= lookback; k++) {
        uint8_t c = combined[total - k];
        if ((c & 0xC0) != 0x80) {
          // Found a leading byte at position (total - k).
          size_t char_start = total - k;
          int expected;
          if ((c & 0x80) == 0)
            expected = 1;
          else if ((c & 0xE0) == 0xC0)
            expected = 2;
          else if ((c & 0xF0) == 0xE0)
            expected = 3;
          else if ((c & 0xF8) == 0xF0)
            expected = 4;
          else
            expected = 1;  // invalid leading byte
          if (total - char_start < (size_t)expected) {
            // The trailing character is incomplete; buffer it.
            complete_len = char_start;
            new_pending = total - char_start;
          }
          break;
        }
        // If every looked-back byte is a continuation byte (invalid UTF-8),
        // fall through with complete_len == total (best effort).
      }
    }

    // Save the incomplete trailing bytes for the next update()/final().
    if (new_pending > 0 && new_pending <= sizeof(cipher->pending_output)) {
      memcpy(cipher->pending_output, combined + complete_len, new_pending);
    }
    cipher->pending_output_len = new_pending;

    JSValue result = JS_NewStringLen(ctx, (const char*)combined, complete_len);
    js_free(ctx, combined);
    return result;
  }

  if (strcmp(encoding, "latin1") == 0 || strcmp(encoding, "binary") == 0) {
    return js_node_bytes_to_latin1_string(ctx, data, len);
  }

  if (strcmp(encoding, "ascii") == 0) {
    return js_node_bytes_to_ascii_string(ctx, data, len);
  }

  // Unknown encoding - fall back to Buffer
  return js_node_cipher_encode_output(ctx, cipher, data, len, NULL, flush);
}

//==============================================================================
// Cipher methods
//==============================================================================

// Cipher.update(data, [inputEncoding], [outputEncoding])
// Supports three call forms:
//   1. update(data)                              - data is Buffer/TypedArray
//   2. update(data, inputEncoding)               - data is string
//   3. update(data, inputEncoding, outputEncoding) - data is string
static JSValue js_node_cipher_update(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSNodeCipher* cipher = JS_GetOpaque2(ctx, this_val, js_node_cipher_class_id);
  if (!cipher) {
    return JS_EXCEPTION;
  }

  if (cipher->finalized) {
    return JS_ThrowTypeError(ctx, "Cipher already finalized");
  }

  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "cipher.update() requires data argument");
  }

  // Parse inputEncoding (argv[1], default "utf8") - used only when data is a string
  const char* input_encoding = NULL;
  bool input_encoding_owned = false;
  if (argc > 1 && JS_IsString(argv[1])) {
    input_encoding = JS_ToCString(ctx, argv[1]);
    input_encoding_owned = true;
  }

  // Parse outputEncoding (argv[2])
  const char* output_encoding = NULL;
  bool output_encoding_owned = false;
  if (argc > 2 && JS_IsString(argv[2])) {
    output_encoding = JS_ToCString(ctx, argv[2]);
    output_encoding_owned = true;
  }

  // Get input data as bytes
  const uint8_t* data = NULL;
  size_t data_len = 0;
  bool data_owned = false;

  if (JS_IsString(argv[0])) {
    // String input - convert to bytes using inputEncoding (default utf8)
    const char* enc = input_encoding ? input_encoding : "utf8";
    uint8_t* str_bytes = NULL;
    size_t str_bytes_len = 0;
    if (!js_node_cipher_string_to_bytes(ctx, argv[0], enc, &str_bytes, &str_bytes_len)) {
      if (input_encoding_owned) JS_FreeCString(ctx, input_encoding);
      if (output_encoding_owned) JS_FreeCString(ctx, output_encoding);
      return JS_EXCEPTION;  // error already thrown
    }
    data = str_bytes;
    data_len = str_bytes_len;
    data_owned = true;
  } else {
    // Buffer / TypedArray / DataView / ArrayBuffer input.
    // jsrt_typed_array_data handles byteOffset correctly (the previous
    // .buffer lookup ignored byteOffset, corrupting subarray views).
    jsrt_str_t ta_data;
    if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &ta_data))) {
      if (input_encoding_owned) JS_FreeCString(ctx, input_encoding);
      if (output_encoding_owned) JS_FreeCString(ctx, output_encoding);
      return JS_ThrowTypeError(ctx, "data must be a Buffer, TypedArray, DataView, or ArrayBuffer");
    }
    data = ta_data.start;
    data_len = ta_data.length;
  }

  // Allocate output buffer (worst case: input + block size for padding)
  size_t max_output_len = data_len + JSRT_AES_BLOCK_SIZE;
  uint8_t* output = js_malloc(ctx, max_output_len);
  if (!output) {
    if (data_owned) free((void*)data);
    if (input_encoding_owned) JS_FreeCString(ctx, input_encoding);
    if (output_encoding_owned) JS_FreeCString(ctx, output_encoding);
    return JS_ThrowOutOfMemory(ctx);
  }

  int output_len = 0;
  int result;

  if (cipher->is_encrypt) {
    result =
        cipher->openssl_funcs->EVP_EncryptUpdate(cipher->evp_ctx, output, &output_len, data, (int)data_len);
  } else {
    result =
        cipher->openssl_funcs->EVP_DecryptUpdate(cipher->evp_ctx, output, &output_len, data, (int)data_len);
  }

  if (data_owned) {
    free((void*)data);
  }

  if (result != 1) {
    js_free(ctx, output);
    if (input_encoding_owned) JS_FreeCString(ctx, input_encoding);
    if (output_encoding_owned) JS_FreeCString(ctx, output_encoding);
    return JS_ThrowInternalError(ctx, "Cipher update failed");
  }

  // Encode output according to outputEncoding
  JSValue js_result = js_node_cipher_encode_output(ctx, cipher, output, (size_t)output_len, output_encoding, false);
  js_free(ctx, output);

  if (input_encoding_owned) JS_FreeCString(ctx, input_encoding);
  if (output_encoding_owned) JS_FreeCString(ctx, output_encoding);

  return js_result;
}

// Cipher.final([outputEncoding])
// Returns any remaining enciphered/deciphered contents. If outputEncoding is
// provided, a string is returned; otherwise a Buffer (Uint8Array) is returned.
static JSValue js_node_cipher_final(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSNodeCipher* cipher = JS_GetOpaque2(ctx, this_val, js_node_cipher_class_id);
  if (!cipher) {
    return JS_EXCEPTION;
  }

  if (cipher->finalized) {
    return JS_ThrowTypeError(ctx, "Cipher already finalized");
  }

  cipher->finalized = true;

  // Allocate output buffer for final block
  uint8_t* output = js_malloc(ctx, JSRT_AES_BLOCK_SIZE + JSRT_GCM_TAG_SIZE);
  if (!output) {
    return JS_ThrowOutOfMemory(ctx);
  }

  int output_len = 0;
  int result;

  if (cipher->is_encrypt) {
    result = cipher->openssl_funcs->EVP_EncryptFinal_ex(cipher->evp_ctx, output, &output_len);
  } else {
    result = cipher->openssl_funcs->EVP_DecryptFinal_ex(cipher->evp_ctx, output, &output_len);
  }

  if (result != 1) {
    js_free(ctx, output);
    return JS_ThrowInternalError(ctx, cipher->is_encrypt
                                          ? "Encryption finalization failed"
                                          : "Decryption failed (authentication error or invalid padding)");
  }

  // For GCM encryption, append auth tag
  if (cipher->is_encrypt && cipher->algorithm == JSRT_SYMMETRIC_AES_GCM) {
    if (cipher->openssl_funcs->EVP_CIPHER_CTX_ctrl(cipher->evp_ctx, EVP_CTRL_GCM_GET_TAG, JSRT_GCM_TAG_SIZE,
                                                   cipher->auth_tag) != 1) {
      js_free(ctx, output);
      return JS_ThrowInternalError(ctx, "Failed to get GCM authentication tag");
    }
  }

  // Parse outputEncoding (argv[0])
  const char* output_encoding = NULL;
  bool output_encoding_owned = false;
  if (argc > 0 && JS_IsString(argv[0])) {
    output_encoding = JS_ToCString(ctx, argv[0]);
    output_encoding_owned = true;
  }

  // Encode output according to outputEncoding. flush=true so any pending
  // incomplete UTF-8 bytes buffered by prior update() calls are emitted.
  JSValue js_result = js_node_cipher_encode_output(ctx, cipher, output, (size_t)output_len, output_encoding, true);
  js_free(ctx, output);

  if (output_encoding_owned) JS_FreeCString(ctx, output_encoding);

  return js_result;
}

// Cipher.setAAD(buffer, [options]) - GCM only
static JSValue js_node_cipher_set_aad(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSNodeCipher* cipher = JS_GetOpaque2(ctx, this_val, js_node_cipher_class_id);
  if (!cipher) {
    return JS_EXCEPTION;
  }

  if (cipher->algorithm != JSRT_SYMMETRIC_AES_GCM) {
    return JS_ThrowTypeError(ctx, "setAAD is only supported for GCM mode");
  }

  if (cipher->finalized) {
    return JS_ThrowTypeError(ctx, "Cipher already finalized");
  }

  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "cipher.setAAD() requires buffer argument");
  }

  // Get AAD buffer (String / TypedArray / DataView / ArrayBuffer).
  // jsrt_to_bytes handles byteOffset correctly (previous .buffer lookup
  // ignored byteOffset) and now also accepts string inputs.
  jsrt_bytes_t aad_bytes;
  if (jsrt_to_bytes(ctx, &aad_bytes, argv[0]) != 0) {
    return JS_ThrowTypeError(ctx, "AAD must be a Buffer, TypedArray, DataView, or string");
  }
  const uint8_t* aad = aad_bytes.start;
  size_t aad_len = aad_bytes.length;

  // Copy AAD data
  if (cipher->aad_data) {
    js_free(ctx, cipher->aad_data);
  }
  cipher->aad_data = js_malloc(ctx, aad_len);
  if (!cipher->aad_data) {
    jsrt_bytes_free(ctx, &aad_bytes);
    return JS_ThrowOutOfMemory(ctx);
  }
  memcpy(cipher->aad_data, aad, aad_len);
  cipher->aad_length = aad_len;

  jsrt_bytes_free(ctx, &aad_bytes);

  // Set AAD in OpenSSL context (only for encryption)
  int len;
  int result;
  if (cipher->is_encrypt) {
    result =
        cipher->openssl_funcs->EVP_EncryptUpdate(cipher->evp_ctx, NULL, &len, cipher->aad_data, cipher->aad_length);
  } else {
    result =
        cipher->openssl_funcs->EVP_DecryptUpdate(cipher->evp_ctx, NULL, &len, cipher->aad_data, cipher->aad_length);
  }

  if (result != 1) {
    return JS_ThrowInternalError(ctx, "Failed to set additional authenticated data");
  }

  return JS_DupValue(ctx, this_val);
}

// Cipher.setAutoPadding(autoPadding) - Node.js crypto standard API
static JSValue js_node_cipher_set_auto_padding(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSNodeCipher* cipher = JS_GetOpaque2(ctx, this_val, js_node_cipher_class_id);
  if (!cipher) {
    return JS_EXCEPTION;
  }
  if (cipher->finalized) {
    return JS_ThrowTypeError(ctx, "Cipher already finalized");
  }
  int pad = 1;
  if (argc >= 1 && !JS_IsUndefined(argv[0])) {
    pad = JS_ToBool(ctx, argv[0]);
  }
  if (!cipher->openssl_funcs || !cipher->openssl_funcs->EVP_CIPHER_CTX_set_padding) {
    return JS_ThrowTypeError(ctx, "setAutoPadding not available");
  }
  int result = cipher->openssl_funcs->EVP_CIPHER_CTX_set_padding(cipher->evp_ctx, pad);
  if (result != 1) {
    return JS_ThrowInternalError(ctx, "Failed to set auto padding");
  }
  return JS_DupValue(ctx, this_val);
}

// Cipher.getAuthTag() - GCM encryption only
static JSValue js_node_cipher_get_auth_tag(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSNodeCipher* cipher = JS_GetOpaque2(ctx, this_val, js_node_cipher_class_id);
  if (!cipher) {
    return JS_EXCEPTION;
  }

  if (cipher->algorithm != JSRT_SYMMETRIC_AES_GCM) {
    return JS_ThrowTypeError(ctx, "getAuthTag is only supported for GCM mode");
  }

  if (!cipher->is_encrypt) {
    return JS_ThrowTypeError(ctx, "getAuthTag is only for encryption");
  }

  if (!cipher->finalized) {
    return JS_ThrowTypeError(ctx, "Must call final() before getAuthTag()");
  }

  // Return auth tag as Buffer
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue array_buffer = JS_NewArrayBufferCopy(ctx, cipher->auth_tag, JSRT_GCM_TAG_SIZE);

  JSValue uint8_array_ctor = JS_GetPropertyStr(ctx, global, "Uint8Array");
  JSValue result = JS_CallConstructor(ctx, uint8_array_ctor, 1, &array_buffer);

  JS_FreeValue(ctx, uint8_array_ctor);
  JS_FreeValue(ctx, global);
  JS_FreeValue(ctx, array_buffer);

  return result;
}

// Decipher.setAuthTag(buffer) - GCM decryption only
static JSValue js_node_cipher_set_auth_tag(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSNodeCipher* cipher = JS_GetOpaque2(ctx, this_val, js_node_cipher_class_id);
  if (!cipher) {
    return JS_EXCEPTION;
  }

  if (cipher->algorithm != JSRT_SYMMETRIC_AES_GCM) {
    return JS_ThrowTypeError(ctx, "setAuthTag is only supported for GCM mode");
  }

  if (cipher->is_encrypt) {
    return JS_ThrowTypeError(ctx, "setAuthTag is only for decryption");
  }

  if (cipher->finalized) {
    return JS_ThrowTypeError(ctx, "Cannot set auth tag after finalization");
  }

  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "cipher.setAuthTag() requires buffer argument");
  }

  // Get auth tag buffer (String / TypedArray / DataView / ArrayBuffer).
  // jsrt_to_bytes handles byteOffset correctly (previous .buffer lookup
  // ignored byteOffset) and now also accepts string inputs.
  jsrt_bytes_t tag_bytes;
  if (jsrt_to_bytes(ctx, &tag_bytes, argv[0]) != 0) {
    return JS_ThrowTypeError(ctx, "Auth tag must be a Buffer, TypedArray, DataView, or string");
  }
  const uint8_t* tag = tag_bytes.start;
  size_t tag_len = tag_bytes.length;

  if (tag_len != JSRT_GCM_TAG_SIZE) {
    jsrt_bytes_free(ctx, &tag_bytes);
    return JS_ThrowTypeError(ctx, "Invalid auth tag length");
  }

  // Copy auth tag
  memcpy(cipher->auth_tag, tag, JSRT_GCM_TAG_SIZE);

  jsrt_bytes_free(ctx, &tag_bytes);

  // Set auth tag in OpenSSL context
  if (cipher->openssl_funcs->EVP_CIPHER_CTX_ctrl(cipher->evp_ctx, EVP_CTRL_GCM_SET_TAG, JSRT_GCM_TAG_SIZE,
                                                 cipher->auth_tag) != 1) {
    return JS_ThrowInternalError(ctx, "Failed to set authentication tag");
  }

  return JS_DupValue(ctx, this_val);
}

// Helper to get OpenSSL cipher
static const void* get_openssl_cipher_for_node(openssl_symmetric_funcs_t* funcs, jsrt_symmetric_algorithm_t alg,
                                               size_t key_length) {
  switch (alg) {
    case JSRT_SYMMETRIC_AES_CBC:
      switch (key_length) {
        case JSRT_AES_128_KEY_SIZE:
          return funcs->EVP_aes_128_cbc ? funcs->EVP_aes_128_cbc() : NULL;
        case JSRT_AES_192_KEY_SIZE:
          return funcs->EVP_aes_192_cbc ? funcs->EVP_aes_192_cbc() : NULL;
        case JSRT_AES_256_KEY_SIZE:
          return funcs->EVP_aes_256_cbc ? funcs->EVP_aes_256_cbc() : NULL;
      }
      break;

    case JSRT_SYMMETRIC_AES_GCM:
      switch (key_length) {
        case JSRT_AES_128_KEY_SIZE:
          return funcs->EVP_aes_128_gcm ? funcs->EVP_aes_128_gcm() : NULL;
        case JSRT_AES_192_KEY_SIZE:
          return funcs->EVP_aes_192_gcm ? funcs->EVP_aes_192_gcm() : NULL;
        case JSRT_AES_256_KEY_SIZE:
          return funcs->EVP_aes_256_gcm ? funcs->EVP_aes_256_gcm() : NULL;
      }
      break;

    case JSRT_SYMMETRIC_AES_CTR:
      switch (key_length) {
        case JSRT_AES_128_KEY_SIZE:
          return funcs->EVP_aes_128_ctr ? funcs->EVP_aes_128_ctr() : NULL;
        case JSRT_AES_192_KEY_SIZE:
          return funcs->EVP_aes_192_ctr ? funcs->EVP_aes_192_ctr() : NULL;
        case JSRT_AES_256_KEY_SIZE:
          return funcs->EVP_aes_256_ctr ? funcs->EVP_aes_256_ctr() : NULL;
      }
      break;

    case JSRT_SYMMETRIC_AES_ECB:
      switch (key_length) {
        case JSRT_AES_128_KEY_SIZE:
          return funcs->EVP_aes_128_ecb ? funcs->EVP_aes_128_ecb() : NULL;
        case JSRT_AES_192_KEY_SIZE:
          return funcs->EVP_aes_192_ecb ? funcs->EVP_aes_192_ecb() : NULL;
        case JSRT_AES_256_KEY_SIZE:
          return funcs->EVP_aes_256_ecb ? funcs->EVP_aes_256_ecb() : NULL;
      }
      break;
  }

  return NULL;
}

// crypto.createCipheriv(algorithm, key, iv, [options])
JSValue js_crypto_create_cipheriv(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 3) {
    return JS_ThrowTypeError(ctx, "createCipheriv() requires algorithm, key, and iv arguments");
  }

  const char* algorithm = JS_ToCString(ctx, argv[0]);
  if (!algorithm) {
    return JS_EXCEPTION;
  }

  // Parse algorithm (e.g., "aes-256-cbc", "aes-128-gcm")
  jsrt_symmetric_algorithm_t alg = JSRT_SYMMETRIC_AES_CBC;
  if (strstr(algorithm, "gcm")) {
    alg = JSRT_SYMMETRIC_AES_GCM;
  } else if (strstr(algorithm, "ctr")) {
    alg = JSRT_SYMMETRIC_AES_CTR;
  } else if (strstr(algorithm, "ecb")) {
    alg = JSRT_SYMMETRIC_AES_ECB;
  } else if (strstr(algorithm, "cbc")) {
    alg = JSRT_SYMMETRIC_AES_CBC;
  } else {
    JS_FreeCString(ctx, algorithm);
    return JS_ThrowTypeError(ctx, "Unsupported cipher algorithm");
  }

  JS_FreeCString(ctx, algorithm);

  // Get key (String / TypedArray / DataView / ArrayBuffer).
  // jsrt_to_bytes handles byteOffset correctly (previous .buffer lookup
  // ignored byteOffset, corrupting subarray views of a key buffer).
  jsrt_bytes_t key_bytes;
  if (jsrt_to_bytes(ctx, &key_bytes, argv[1]) != 0) {
    return JS_ThrowTypeError(ctx, "Invalid key: must be a Buffer, TypedArray, DataView, or string");
  }
  const uint8_t* key_data = key_bytes.start;
  size_t key_len = key_bytes.length;

  if (key_len != JSRT_AES_128_KEY_SIZE && key_len != JSRT_AES_192_KEY_SIZE && key_len != JSRT_AES_256_KEY_SIZE) {
    jsrt_bytes_free(ctx, &key_bytes);
    return JS_ThrowTypeError(ctx, "Invalid key: must be 16, 24, or 32 bytes");
  }

  // Get IV (String / TypedArray / DataView / ArrayBuffer).
  // ECB mode takes no IV: Node.js accepts null/undefined there.
  jsrt_bytes_t iv_bytes = {0};
  if (alg == JSRT_SYMMETRIC_AES_ECB &&
      (JS_IsNull(argv[2]) || JS_IsUndefined(argv[2]))) {
    /* no IV for ECB */
  } else if (jsrt_to_bytes(ctx, &iv_bytes, argv[2]) != 0) {
    jsrt_bytes_free(ctx, &key_bytes);
    return JS_ThrowTypeError(ctx, "Invalid IV: must be a Buffer, TypedArray, DataView, or string");
  }
  const uint8_t* iv_data = iv_bytes.start;
  size_t iv_len = iv_bytes.length;

  // Load OpenSSL functions
  openssl_symmetric_funcs_t* funcs = jsrt_get_openssl_symmetric_funcs();
  if (!funcs || !funcs->EVP_CIPHER_CTX_new) {
    jsrt_bytes_free(ctx, &iv_bytes);
    jsrt_bytes_free(ctx, &key_bytes);
    return JS_ThrowInternalError(ctx, "OpenSSL symmetric functions not available");
  }

  // Get cipher
  const void* cipher = get_openssl_cipher_for_node(funcs, alg, key_len);
  if (!cipher) {
    jsrt_bytes_free(ctx, &iv_bytes);
    jsrt_bytes_free(ctx, &key_bytes);
    return JS_ThrowTypeError(ctx, "Unsupported cipher algorithm or key length");
  }

  // Create EVP context
  void* evp_ctx = funcs->EVP_CIPHER_CTX_new();
  if (!evp_ctx) {
    jsrt_bytes_free(ctx, &iv_bytes);
    jsrt_bytes_free(ctx, &key_bytes);
    return JS_ThrowInternalError(ctx, "Failed to create cipher context");
  }

  // Initialize encryption
  int result;
  if (alg == JSRT_SYMMETRIC_AES_GCM) {
    // GCM requires special initialization
    result = funcs->EVP_EncryptInit_ex(evp_ctx, cipher, NULL, NULL, NULL);
    if (result == 1) {
      result = funcs->EVP_CIPHER_CTX_ctrl(evp_ctx, EVP_CTRL_GCM_SET_IVLEN, iv_len, NULL);
    }
    if (result == 1) {
      result = funcs->EVP_EncryptInit_ex(evp_ctx, NULL, NULL, key_data, iv_data);
    }
  } else {
    result = funcs->EVP_EncryptInit_ex(evp_ctx, cipher, NULL, key_data, iv_data);
  }

  if (result != 1) {
    funcs->EVP_CIPHER_CTX_free(evp_ctx);
    jsrt_bytes_free(ctx, &iv_bytes);
    jsrt_bytes_free(ctx, &key_bytes);
    return JS_ThrowInternalError(ctx, "Failed to initialize cipher");
  }

  // Create Cipher object
  JSNodeCipher* cipher_obj = js_mallocz(ctx, sizeof(JSNodeCipher));
  if (!cipher_obj) {
    funcs->EVP_CIPHER_CTX_free(evp_ctx);
    jsrt_bytes_free(ctx, &iv_bytes);
    jsrt_bytes_free(ctx, &key_bytes);
    return JS_ThrowOutOfMemory(ctx);
  }

  cipher_obj->ctx = ctx;
  cipher_obj->algorithm = alg;
  cipher_obj->evp_ctx = evp_ctx;
  cipher_obj->openssl_funcs = funcs;
  cipher_obj->is_encrypt = true;
  cipher_obj->finalized = false;

  // Copy key and IV for reference
  cipher_obj->key_data = js_malloc(ctx, key_len);
  cipher_obj->iv_data = js_malloc(ctx, iv_len ? iv_len : 1);  /* ECB has no IV; avoid malloc(0) returning NULL */
  if (!cipher_obj->key_data || !cipher_obj->iv_data) {
    if (cipher_obj->key_data)
      js_free(ctx, cipher_obj->key_data);
    if (cipher_obj->iv_data)
      js_free(ctx, cipher_obj->iv_data);
    funcs->EVP_CIPHER_CTX_free(evp_ctx);
    js_free(ctx, cipher_obj);
    jsrt_bytes_free(ctx, &iv_bytes);
    jsrt_bytes_free(ctx, &key_bytes);
    return JS_ThrowOutOfMemory(ctx);
  }

  memcpy(cipher_obj->key_data, key_data, key_len);
  cipher_obj->key_length = key_len;
  memcpy(cipher_obj->iv_data, iv_data, iv_len);
  cipher_obj->iv_length = iv_len;

  // Key and IV have been copied; release the temporary views.
  jsrt_bytes_free(ctx, &iv_bytes);
  jsrt_bytes_free(ctx, &key_bytes);

  // Create JS object
  JSValue obj = JS_NewObjectClass(ctx, js_node_cipher_class_id);
  if (JS_IsException(obj)) {
    js_free(ctx, cipher_obj->key_data);
    js_free(ctx, cipher_obj->iv_data);
    funcs->EVP_CIPHER_CTX_free(evp_ctx);
    js_free(ctx, cipher_obj);
    return obj;
  }

  JS_SetOpaque(obj, cipher_obj);

  // Add methods
  JS_SetPropertyStr(ctx, obj, "update", JS_NewCFunction(ctx, js_node_cipher_update, "update", 3));
  JS_SetPropertyStr(ctx, obj, "setAutoPadding", JS_NewCFunction(ctx, js_node_cipher_set_auto_padding, "setAutoPadding", 1));
  JS_SetPropertyStr(ctx, obj, "final", JS_NewCFunction(ctx, js_node_cipher_final, "final", 1));

  if (alg == JSRT_SYMMETRIC_AES_GCM) {
    JS_SetPropertyStr(ctx, obj, "setAAD", JS_NewCFunction(ctx, js_node_cipher_set_aad, "setAAD", 2));
    JS_SetPropertyStr(ctx, obj, "getAuthTag", JS_NewCFunction(ctx, js_node_cipher_get_auth_tag, "getAuthTag", 0));
  }

  return obj;
}

// crypto.createDecipheriv(algorithm, key, iv, [options])
JSValue js_crypto_create_decipheriv(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 3) {
    return JS_ThrowTypeError(ctx, "createDecipheriv() requires algorithm, key, and iv arguments");
  }

  const char* algorithm = JS_ToCString(ctx, argv[0]);
  if (!algorithm) {
    return JS_EXCEPTION;
  }

  // Parse algorithm
  jsrt_symmetric_algorithm_t alg = JSRT_SYMMETRIC_AES_CBC;
  if (strstr(algorithm, "gcm")) {
    alg = JSRT_SYMMETRIC_AES_GCM;
  } else if (strstr(algorithm, "ctr")) {
    alg = JSRT_SYMMETRIC_AES_CTR;
  } else if (strstr(algorithm, "ecb")) {
    alg = JSRT_SYMMETRIC_AES_ECB;
  } else if (strstr(algorithm, "cbc")) {
    alg = JSRT_SYMMETRIC_AES_CBC;
  } else {
    JS_FreeCString(ctx, algorithm);
    return JS_ThrowTypeError(ctx, "Unsupported decipher algorithm");
  }

  JS_FreeCString(ctx, algorithm);

  // Get key (String / TypedArray / DataView / ArrayBuffer).
  // jsrt_to_bytes handles byteOffset correctly (previous .buffer lookup
  // ignored byteOffset, corrupting subarray views of a key buffer).
  jsrt_bytes_t key_bytes;
  if (jsrt_to_bytes(ctx, &key_bytes, argv[1]) != 0) {
    return JS_ThrowTypeError(ctx, "Invalid key: must be a Buffer, TypedArray, DataView, or string");
  }
  const uint8_t* key_data = key_bytes.start;
  size_t key_len = key_bytes.length;

  if (key_len != JSRT_AES_128_KEY_SIZE && key_len != JSRT_AES_192_KEY_SIZE && key_len != JSRT_AES_256_KEY_SIZE) {
    jsrt_bytes_free(ctx, &key_bytes);
    return JS_ThrowTypeError(ctx, "Invalid key: must be 16, 24, or 32 bytes");
  }

  // Get IV (String / TypedArray / DataView / ArrayBuffer).
  // ECB mode takes no IV: Node.js accepts null/undefined there.
  jsrt_bytes_t iv_bytes = {0};
  if (alg == JSRT_SYMMETRIC_AES_ECB &&
      (JS_IsNull(argv[2]) || JS_IsUndefined(argv[2]))) {
    /* no IV for ECB */
  } else if (jsrt_to_bytes(ctx, &iv_bytes, argv[2]) != 0) {
    jsrt_bytes_free(ctx, &key_bytes);
    return JS_ThrowTypeError(ctx, "Invalid IV: must be a Buffer, TypedArray, DataView, or string");
  }
  const uint8_t* iv_data = iv_bytes.start;
  size_t iv_len = iv_bytes.length;

  // Load OpenSSL functions
  openssl_symmetric_funcs_t* funcs = jsrt_get_openssl_symmetric_funcs();
  if (!funcs || !funcs->EVP_CIPHER_CTX_new) {
    jsrt_bytes_free(ctx, &iv_bytes);
    jsrt_bytes_free(ctx, &key_bytes);
    return JS_ThrowInternalError(ctx, "OpenSSL symmetric functions not available");
  }

  // Get cipher
  const void* cipher = get_openssl_cipher_for_node(funcs, alg, key_len);
  if (!cipher) {
    jsrt_bytes_free(ctx, &iv_bytes);
    jsrt_bytes_free(ctx, &key_bytes);
    return JS_ThrowTypeError(ctx, "Unsupported decipher algorithm or key length");
  }

  // Create EVP context
  void* evp_ctx = funcs->EVP_CIPHER_CTX_new();
  if (!evp_ctx) {
    jsrt_bytes_free(ctx, &iv_bytes);
    jsrt_bytes_free(ctx, &key_bytes);
    return JS_ThrowInternalError(ctx, "Failed to create decipher context");
  }

  // Initialize decryption
  int result;
  if (alg == JSRT_SYMMETRIC_AES_GCM) {
    // GCM requires special initialization
    result = funcs->EVP_DecryptInit_ex(evp_ctx, cipher, NULL, NULL, NULL);
    if (result == 1) {
      result = funcs->EVP_CIPHER_CTX_ctrl(evp_ctx, EVP_CTRL_GCM_SET_IVLEN, iv_len, NULL);
    }
    if (result == 1) {
      result = funcs->EVP_DecryptInit_ex(evp_ctx, NULL, NULL, key_data, iv_data);
    }
  } else {
    result = funcs->EVP_DecryptInit_ex(evp_ctx, cipher, NULL, key_data, iv_data);
  }

  if (result != 1) {
    funcs->EVP_CIPHER_CTX_free(evp_ctx);
    jsrt_bytes_free(ctx, &iv_bytes);
    jsrt_bytes_free(ctx, &key_bytes);
    return JS_ThrowInternalError(ctx, "Failed to initialize decipher");
  }

  // Create Decipher object
  JSNodeCipher* cipher_obj = js_mallocz(ctx, sizeof(JSNodeCipher));
  if (!cipher_obj) {
    funcs->EVP_CIPHER_CTX_free(evp_ctx);
    jsrt_bytes_free(ctx, &iv_bytes);
    jsrt_bytes_free(ctx, &key_bytes);
    return JS_ThrowOutOfMemory(ctx);
  }

  cipher_obj->ctx = ctx;
  cipher_obj->algorithm = alg;
  cipher_obj->evp_ctx = evp_ctx;
  cipher_obj->openssl_funcs = funcs;
  cipher_obj->is_encrypt = false;
  cipher_obj->finalized = false;

  // Copy key and IV for reference
  cipher_obj->key_data = js_malloc(ctx, key_len);
  cipher_obj->iv_data = js_malloc(ctx, iv_len ? iv_len : 1);  /* ECB has no IV; avoid malloc(0) returning NULL */
  if (!cipher_obj->key_data || !cipher_obj->iv_data) {
    if (cipher_obj->key_data)
      js_free(ctx, cipher_obj->key_data);
    if (cipher_obj->iv_data)
      js_free(ctx, cipher_obj->iv_data);
    funcs->EVP_CIPHER_CTX_free(evp_ctx);
    js_free(ctx, cipher_obj);
    jsrt_bytes_free(ctx, &iv_bytes);
    jsrt_bytes_free(ctx, &key_bytes);
    return JS_ThrowOutOfMemory(ctx);
  }

  memcpy(cipher_obj->key_data, key_data, key_len);
  cipher_obj->key_length = key_len;
  memcpy(cipher_obj->iv_data, iv_data, iv_len);
  cipher_obj->iv_length = iv_len;

  // Key and IV have been copied; release the temporary views.
  jsrt_bytes_free(ctx, &iv_bytes);
  jsrt_bytes_free(ctx, &key_bytes);

  // Create JS object
  JSValue obj = JS_NewObjectClass(ctx, js_node_cipher_class_id);
  if (JS_IsException(obj)) {
    js_free(ctx, cipher_obj->key_data);
    js_free(ctx, cipher_obj->iv_data);
    funcs->EVP_CIPHER_CTX_free(evp_ctx);
    js_free(ctx, cipher_obj);
    return obj;
  }

  JS_SetOpaque(obj, cipher_obj);

  // Add methods
  JS_SetPropertyStr(ctx, obj, "update", JS_NewCFunction(ctx, js_node_cipher_update, "update", 3));
  JS_SetPropertyStr(ctx, obj, "setAutoPadding", JS_NewCFunction(ctx, js_node_cipher_set_auto_padding, "setAutoPadding", 1));
  JS_SetPropertyStr(ctx, obj, "final", JS_NewCFunction(ctx, js_node_cipher_final, "final", 1));

  if (alg == JSRT_SYMMETRIC_AES_GCM) {
    JS_SetPropertyStr(ctx, obj, "setAAD", JS_NewCFunction(ctx, js_node_cipher_set_aad, "setAAD", 2));
    JS_SetPropertyStr(ctx, obj, "setAuthTag", JS_NewCFunction(ctx, js_node_cipher_set_auth_tag, "setAuthTag", 1));
  }

  return obj;
}

// Initialize Cipher class
void js_node_cipher_init_class(JSRuntime* rt) {
  JS_NewClassID(&js_node_cipher_class_id);
  JS_NewClass(rt, js_node_cipher_class_id, &js_node_cipher_class);
}
