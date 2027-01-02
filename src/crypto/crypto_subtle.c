#include "crypto_subtle.h"

#include <stdlib.h>
#include <string.h>
#include <uv.h>

#include "../util/debug.h"
#include "../util/jsutils.h"

// Free callback for ArrayBuffers wrapping malloc'd crypto results (RSA uses malloc).
static void jsrt_subtle_buf_free(JSRuntime* rt, void* opaque, void* ptr) {
  (void)rt; (void)opaque;
  free(ptr);
}
#include "crypto.h"
#include "crypto_digest.h"
#include "crypto_ec.h"
#include "crypto_hmac.h"
#include "crypto_kdf.h"
#include "crypto_rsa.h"
#include "crypto_symmetric.h"

// openssl_handle and JSRT_DLSYM are provided by crypto.h

// Base64URL encoding table (RFC 7515 - differs from standard Base64)
static const char base64url_encode_table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

// Base64URL decoding table
static const uint8_t base64url_decode_table[256] = {
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 62,  255, 255, 52,  53,  54,  55,  56,  57,  58,  59,  60,  61,  255, 255, 255, 255, 255, 255, 255, 0,
    1,   2,   3,   4,   5,   6,   7,   8,   9,   10,  11,  12,  13,  14,  15,  16,  17,  18,  19,  20,  21,  22,
    23,  24,  25,  255, 255, 255, 255, 63,  255, 26,  27,  28,  29,  30,  31,  32,  33,  34,  35,  36,  37,  38,
    39,  40,  41,  42,  43,  44,  45,  46,  47,  48,  49,  50,  51,  255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255};

// Base64URL encode function (no padding)
static char* base64url_encode(const uint8_t* input, size_t input_len, size_t* output_len) {
  if (!input || input_len == 0) {
    if (output_len)
      *output_len = 0;
    return NULL;
  }

  *output_len = 4 * ((input_len + 2) / 3);
  char* output = malloc(*output_len + 1);
  if (!output)
    return NULL;

  size_t j = 0;
  for (size_t i = 0; i < input_len; i += 3) {
    uint32_t octet_a = input[i];
    uint32_t octet_b = (i + 1 < input_len) ? input[i + 1] : 0;
    uint32_t octet_c = (i + 2 < input_len) ? input[i + 2] : 0;

    uint32_t triple = (octet_a << 16) + (octet_b << 8) + octet_c;

    output[j++] = base64url_encode_table[(triple >> 18) & 63];
    output[j++] = base64url_encode_table[(triple >> 12) & 63];
    if (i + 1 < input_len) {
      output[j++] = base64url_encode_table[(triple >> 6) & 63];
    }
    if (i + 2 < input_len) {
      output[j++] = base64url_encode_table[triple & 63];
    }
  }

  *output_len = j;  // Actual length without padding
  output[j] = '\0';
  return output;
}

// Base64URL decode function (no padding expected)
static uint8_t* base64url_decode(const char* input, size_t input_len, size_t* output_len) {
  if (!input || input_len == 0) {
    if (output_len)
      *output_len = 0;
    return NULL;
  }

  // Calculate output length
  *output_len = input_len * 3 / 4;
  if (input_len % 4 == 2)
    *output_len += 1;
  else if (input_len % 4 == 3)
    *output_len += 2;

  uint8_t* output = malloc(*output_len + 1);
  if (!output)
    return NULL;

  size_t output_pos = 0;
  uint32_t accumulator = 0;
  int bits_accumulated = 0;

  for (size_t i = 0; i < input_len; i++) {
    uint8_t value = base64url_decode_table[(unsigned char)input[i]];
    if (value == 255) {  // Invalid character
      free(output);
      return NULL;
    }

    accumulator = (accumulator << 6) | value;
    bits_accumulated += 6;

    if (bits_accumulated >= 8) {
      output[output_pos++] = (accumulator >> (bits_accumulated - 8)) & 255;
      bits_accumulated -= 8;
    }
  }

  *output_len = output_pos;
  return output;
}

// Algorithm name to enum mapping
static const struct {
  const char* name;
  jsrt_crypto_algorithm_t algorithm;
} algorithm_map[] = {{"SHA-1", JSRT_CRYPTO_ALG_SHA1},
                     {"SHA-224", JSRT_CRYPTO_ALG_SHA224},
                     {"SHA-256", JSRT_CRYPTO_ALG_SHA256},
                     {"SHA-384", JSRT_CRYPTO_ALG_SHA384},
                     {"SHA-512", JSRT_CRYPTO_ALG_SHA512},
                     {"AES-CBC", JSRT_CRYPTO_ALG_AES_CBC},
                     {"AES-GCM", JSRT_CRYPTO_ALG_AES_GCM},
                     {"AES-CTR", JSRT_CRYPTO_ALG_AES_CTR},
                     {"RSA-OAEP", JSRT_CRYPTO_ALG_RSA_OAEP},
                     {"RSA-PSS", JSRT_CRYPTO_ALG_RSA_PSS},
                     {"RSASSA-PKCS1-v1_5", JSRT_CRYPTO_ALG_RSASSA_PKCS1_V1_5},
                     {"RSA-PKCS1-v1_5", JSRT_CRYPTO_ALG_RSA_PKCS1_V1_5},
                     {"ECDSA", JSRT_CRYPTO_ALG_ECDSA},
                     {"ECDH", JSRT_CRYPTO_ALG_ECDH},
                     {"HMAC", JSRT_CRYPTO_ALG_HMAC},
                     {"PBKDF2", JSRT_CRYPTO_ALG_PBKDF2},
                     {"HKDF", JSRT_CRYPTO_ALG_HKDF},
                     {"SM3", JSRT_CRYPTO_ALG_SM3},
                     {NULL, JSRT_CRYPTO_ALG_UNKNOWN}};

// Parse algorithm parameter
jsrt_crypto_algorithm_t jsrt_crypto_parse_algorithm(JSContext* ctx, JSValue algorithm) {
  if (JS_IsString(algorithm)) {
    const char* alg_name = JS_ToCString(ctx, algorithm);
    if (!alg_name)
      return JSRT_CRYPTO_ALG_UNKNOWN;

    for (int i = 0; algorithm_map[i].name != NULL; i++) {
      if (strcmp(alg_name, algorithm_map[i].name) == 0) {
        JS_FreeCString(ctx, alg_name);
        return algorithm_map[i].algorithm;
      }
    }
    JS_FreeCString(ctx, alg_name);
  } else if (JS_IsObject(algorithm)) {
    JSValue name_val = JS_GetPropertyStr(ctx, algorithm, "name");
    if (JS_IsString(name_val)) {
      const char* alg_name = JS_ToCString(ctx, name_val);
      if (alg_name) {
        for (int i = 0; algorithm_map[i].name != NULL; i++) {
          if (strcmp(alg_name, algorithm_map[i].name) == 0) {
            JS_FreeCString(ctx, alg_name);
            JS_FreeValue(ctx, name_val);
            return algorithm_map[i].algorithm;
          }
        }
        JS_FreeCString(ctx, alg_name);
      }
    }
    JS_FreeValue(ctx, name_val);
  }

  return JSRT_CRYPTO_ALG_UNKNOWN;
}

// Convert algorithm enum to string
const char* jsrt_crypto_algorithm_to_string(jsrt_crypto_algorithm_t alg) {
  for (int i = 0; algorithm_map[i].name != NULL; i++) {
    if (algorithm_map[i].algorithm == alg) {
      return algorithm_map[i].name;
    }
  }
  return "Unknown";
}

// Check if algorithm is supported
bool jsrt_crypto_is_algorithm_supported(jsrt_crypto_algorithm_t alg) {
  switch (alg) {
    // Digest algorithms
    case JSRT_CRYPTO_ALG_SHA1:
    case JSRT_CRYPTO_ALG_SHA224:
    case JSRT_CRYPTO_ALG_SHA256:
    case JSRT_CRYPTO_ALG_SHA384:
    case JSRT_CRYPTO_ALG_SHA512:
      return true;
    case JSRT_CRYPTO_ALG_SM3:
      return true;

    // Symmetric encryption algorithms
    case JSRT_CRYPTO_ALG_AES_CBC:
      return true;  // Implemented
    case JSRT_CRYPTO_ALG_AES_GCM:
      return true;  // Implemented
    case JSRT_CRYPTO_ALG_AES_CTR:
      return true;  // Implemented

    // Message authentication codes
    case JSRT_CRYPTO_ALG_HMAC:
      return true;  // Implemented

    // Asymmetric encryption algorithms
    case JSRT_CRYPTO_ALG_RSA_OAEP:
      return true;  // Implemented
    case JSRT_CRYPTO_ALG_RSA_PKCS1_V1_5:
      return true;  // Implemented
    case JSRT_CRYPTO_ALG_RSASSA_PKCS1_V1_5:
      return true;  // Implemented
    case JSRT_CRYPTO_ALG_RSA_PSS:
      return true;  // Fixed OpenSSL 3.x compatibility

    // Elliptic curve algorithms
    case JSRT_CRYPTO_ALG_ECDSA:
      return true;  // Implemented
    case JSRT_CRYPTO_ALG_ECDH:
      return true;  // Implemented

    // Key derivation functions
    case JSRT_CRYPTO_ALG_PBKDF2:
      return true;  // Implemented
    case JSRT_CRYPTO_ALG_HKDF:
      return true;  // Implemented

    default:
      return false;
  }
}

// Throw WebCrypto specific errors
JSValue jsrt_crypto_throw_error(JSContext* ctx, const char* name, const char* message) {
  JSValue error = JS_NewError(ctx);
  JS_SetPropertyStr(ctx, error, "name", JS_NewString(ctx, name));
  JS_SetPropertyStr(ctx, error, "message", JS_NewString(ctx, message));
  return error;  // Return error object directly, don't throw here
}

// Memory management functions
JSRTCryptoKey* jsrt_crypto_key_new(void) {
  JSRTCryptoKey* key = malloc(sizeof(JSRTCryptoKey));
  if (key) {
    memset(key, 0, sizeof(JSRTCryptoKey));
  }
  return key;
}

void jsrt_crypto_key_free(JSRTCryptoKey* key) {
  if (key) {
    free(key->algorithm_name);
    free(key->key_type);
    // TODO: Free OpenSSL key structure
    free(key);
  }
}

JSRTCryptoAsyncOperation* jsrt_crypto_async_operation_new(void) {
  JSRTCryptoAsyncOperation* op = malloc(sizeof(JSRTCryptoAsyncOperation));
  if (op) {
    memset(op, 0, sizeof(JSRTCryptoAsyncOperation));
  }
  return op;
}

void jsrt_crypto_async_operation_free(JSRTCryptoAsyncOperation* op) {
  if (op) {
    free(op->input_data);
    free(op->output_data);
    free(op->error_message);
    if (op->op_data.cipher.iv) {
      free(op->op_data.cipher.iv);
    }
    free(op);
  }
}

// Create a resolved Promise with the given value
static JSValue create_resolved_promise(JSContext* ctx, JSValue value) {
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue promise_ctor = JS_GetPropertyStr(ctx, global, "Promise");
  JS_FreeValue(ctx, global);

  if (JS_IsUndefined(promise_ctor)) {
    // Fallback: return value directly if Promise is not available
    JS_FreeValue(ctx, value);
    return JS_UNDEFINED;
  }

  JSValue resolve_func = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
  JSValue promise = JS_Call(ctx, resolve_func, promise_ctor, 1, &value);

  JS_FreeValue(ctx, value);
  JS_FreeValue(ctx, promise_ctor);
  JS_FreeValue(ctx, resolve_func);

  return promise;
}

// Create a rejected Promise with the given error
static JSValue create_rejected_promise(JSContext* ctx, JSValue error) {
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue promise_ctor = JS_GetPropertyStr(ctx, global, "Promise");
  JS_FreeValue(ctx, global);

  if (JS_IsUndefined(promise_ctor)) {
    // Fallback: throw error directly if Promise is not available
    JS_Throw(ctx, error);
    return JS_EXCEPTION;
  }

  JSValue reject_func = JS_GetPropertyStr(ctx, promise_ctor, "reject");
  JSValue promise = JS_Call(ctx, reject_func, promise_ctor, 1, &error);

  JS_FreeValue(ctx, error);
  JS_FreeValue(ctx, promise_ctor);
  JS_FreeValue(ctx, reject_func);

  return promise;
}

// crypto.subtle.digest implementation - synchronous for now
JSValue jsrt_subtle_digest(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    JSValue error = jsrt_crypto_throw_error(ctx, "TypeError", "digest requires 2 arguments");
    return create_rejected_promise(ctx, error);
  }

  // Parse algorithm
  jsrt_crypto_algorithm_t alg = jsrt_crypto_parse_algorithm(ctx, argv[0]);
  if (alg == JSRT_CRYPTO_ALG_UNKNOWN) {
    JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Unsupported algorithm");
    return create_rejected_promise(ctx, error);
  }

  if (!jsrt_crypto_is_algorithm_supported(alg)) {
    JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Algorithm not yet implemented");
    return create_rejected_promise(ctx, error);
  }

  // Get data to hash - accept ArrayBuffer / TypedArray / DataView uniformly
  jsrt_str_t data;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[1], &data))) {
    JSValue error = jsrt_crypto_throw_error(ctx, "TypeError", "Data must be an ArrayBuffer or TypedArray");
    return create_rejected_promise(ctx, error);
  }

  // Perform digest operation synchronously
  uint8_t* digest_output;
  size_t digest_length;

  int digest_result = jsrt_crypto_digest_data(alg, data.start, data.length, &digest_output, &digest_length);

  if (digest_result != 0) {
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Digest operation failed");
    return create_rejected_promise(ctx, error);
  }

  // Create result ArrayBuffer
  JSValue result = JS_NewArrayBuffer(ctx, digest_output, digest_length, NULL, NULL, 0);

  // Return resolved promise
  return create_resolved_promise(ctx, result);
}

// crypto.subtle.encrypt implementation
JSValue jsrt_subtle_encrypt(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 3) {
    JSValue error = jsrt_crypto_throw_error(ctx, "TypeError", "encrypt requires 3 arguments");
    return create_rejected_promise(ctx, error);
  }

  // Parse algorithm (first argument)
  jsrt_crypto_algorithm_t alg = jsrt_crypto_parse_algorithm(ctx, argv[0]);
  if (alg == JSRT_CRYPTO_ALG_UNKNOWN) {
    JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Unsupported algorithm");
    return create_rejected_promise(ctx, error);
  }

  if (!jsrt_crypto_is_algorithm_supported(alg)) {
    JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Algorithm not yet implemented");
    return create_rejected_promise(ctx, error);
  }

  // Validate that this is an encryption algorithm
  if (alg != JSRT_CRYPTO_ALG_AES_CBC && alg != JSRT_CRYPTO_ALG_AES_GCM && alg != JSRT_CRYPTO_ALG_AES_CTR &&
      alg != JSRT_CRYPTO_ALG_RSA_OAEP && alg != JSRT_CRYPTO_ALG_RSA_PKCS1_V1_5) {
    JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Algorithm not suitable for encryption");
    return create_rejected_promise(ctx, error);
  }

  // Get key data from CryptoKey object (second argument)
  JSValue key_data_val = JS_GetPropertyStr(ctx, argv[1], "__keyData");
  if (JS_IsUndefined(key_data_val)) {
    JS_FreeValue(ctx, key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Invalid CryptoKey object");
    return create_rejected_promise(ctx, error);
  }

  size_t key_data_size;
  uint8_t* key_data = JS_GetArrayBuffer(ctx, &key_data_size, key_data_val);
  if (!key_data) {
    JS_FreeValue(ctx, key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Invalid key data");
    return create_rejected_promise(ctx, error);
  }

  // Get plaintext data (third argument) - accept ArrayBuffer / TypedArray / DataView uniformly
  jsrt_str_t plaintext;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[2], &plaintext))) {
    JS_FreeValue(ctx, key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "TypeError", "Data must be an ArrayBuffer or TypedArray");
    return create_rejected_promise(ctx, error);
  }

  // For AES-CBC, get IV from algorithm parameters
  if (alg == JSRT_CRYPTO_ALG_AES_CBC) {
    JSValue iv_val = JS_GetPropertyStr(ctx, argv[0], "iv");
    if (JS_IsUndefined(iv_val)) {
      JS_FreeValue(ctx, key_data_val);
      JS_FreeValue(ctx, iv_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "AES-CBC requires IV parameter");
      return create_rejected_promise(ctx, error);
    }

    jsrt_str_t iv;
    if (JS_IsException(jsrt_typed_array_data(ctx, iv_val, &iv))) {
      JS_FreeValue(ctx, key_data_val);
      JS_FreeValue(ctx, iv_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Invalid IV for AES-CBC");
      return create_rejected_promise(ctx, error);
    }

    if (iv.length != JSRT_AES_CBC_IV_SIZE) {
      JS_FreeValue(ctx, key_data_val);
      JS_FreeValue(ctx, iv_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Invalid IV for AES-CBC");
      return create_rejected_promise(ctx, error);
    }

    // Set up encryption parameters
    jsrt_symmetric_params_t* params = malloc(sizeof(jsrt_symmetric_params_t));
    if (!params) {
      JS_FreeValue(ctx, key_data_val);
      JS_FreeValue(ctx, iv_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Memory allocation failed");
      return create_rejected_promise(ctx, error);
    }

    params->algorithm = JSRT_SYMMETRIC_AES_CBC;
    params->key_data = key_data;
    params->key_length = key_data_size;
    params->params.cbc.iv = (uint8_t*)iv.start;
    params->params.cbc.iv_length = iv.length;

    // Perform encryption
    uint8_t* ciphertext_data;
    size_t ciphertext_size;
    int result = jsrt_crypto_aes_encrypt(params, plaintext.start, plaintext.length, &ciphertext_data, &ciphertext_size);

    // Clean up
    free(params);
    JS_FreeValue(ctx, key_data_val);
    JS_FreeValue(ctx, iv_val);

    if (result != 0) {
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Encryption operation failed");
      return create_rejected_promise(ctx, error);
    }

    // Create result ArrayBuffer
    JSValue result_buffer = JS_NewArrayBuffer(ctx, ciphertext_data, ciphertext_size, NULL, NULL, 0);
    return create_resolved_promise(ctx, result_buffer);
  }

  // For AES-GCM, get IV and optional additionalData from algorithm parameters
  if (alg == JSRT_CRYPTO_ALG_AES_GCM) {
    JSValue iv_val = JS_GetPropertyStr(ctx, argv[0], "iv");
    if (JS_IsUndefined(iv_val)) {
      JS_FreeValue(ctx, key_data_val);
      JS_FreeValue(ctx, iv_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "AES-GCM requires IV parameter");
      return create_rejected_promise(ctx, error);
    }

    jsrt_str_t iv;
    if (JS_IsException(jsrt_typed_array_data(ctx, iv_val, &iv))) {
      JS_FreeValue(ctx, key_data_val);
      JS_FreeValue(ctx, iv_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Invalid IV for AES-GCM");
      return create_rejected_promise(ctx, error);
    }

    // Get optional additionalData
    JSValue additionalData_val = JS_GetPropertyStr(ctx, argv[0], "additionalData");
    jsrt_str_t additional_data = {NULL, 0};

    if (!JS_IsUndefined(additionalData_val) && !JS_IsNull(additionalData_val)) {
      // additionalData is optional - only fail silently if not a typed array
      jsrt_typed_array_data(ctx, additionalData_val, &additional_data);
    }

    // Get optional tagLength (default to 16 bytes)
    JSValue tagLength_val = JS_GetPropertyStr(ctx, argv[0], "tagLength");
    uint32_t tag_length = JSRT_GCM_TAG_SIZE;  // Default 16 bytes
    if (!JS_IsUndefined(tagLength_val)) {
      JS_ToUint32(ctx, &tag_length, tagLength_val);
      if (tag_length < 12 || tag_length > 16 || tag_length % 4 != 0) {
        tag_length = JSRT_GCM_TAG_SIZE;  // Use default if invalid
      }
    }

    // Set up encryption parameters
    jsrt_symmetric_params_t* params = malloc(sizeof(jsrt_symmetric_params_t));
    if (!params) {
      JS_FreeValue(ctx, key_data_val);
      JS_FreeValue(ctx, iv_val);
      JS_FreeValue(ctx, additionalData_val);
      JS_FreeValue(ctx, tagLength_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Memory allocation failed");
      return create_rejected_promise(ctx, error);
    }

    params->algorithm = JSRT_SYMMETRIC_AES_GCM;
    params->key_data = key_data;
    params->key_length = key_data_size;
    params->params.gcm.iv = (uint8_t*)iv.start;
    params->params.gcm.iv_length = iv.length;
    params->params.gcm.additional_data = (uint8_t*)additional_data.start;
    params->params.gcm.additional_data_length = additional_data.length;
    params->params.gcm.tag_length = tag_length;

    // Perform encryption
    uint8_t* ciphertext_data;
    size_t ciphertext_size;
    int result = jsrt_crypto_aes_encrypt(params, plaintext.start, plaintext.length, &ciphertext_data, &ciphertext_size);

    // Clean up
    free(params);
    JS_FreeValue(ctx, key_data_val);
    JS_FreeValue(ctx, iv_val);
    JS_FreeValue(ctx, additionalData_val);
    JS_FreeValue(ctx, tagLength_val);

    if (result != 0) {
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Encryption operation failed");
      return create_rejected_promise(ctx, error);
    }

    // Create result ArrayBuffer
    JSValue result_buffer = JS_NewArrayBuffer(ctx, ciphertext_data, ciphertext_size, NULL, NULL, 0);
    return create_resolved_promise(ctx, result_buffer);
  }

  // For AES-CTR, get counter from algorithm parameters
  if (alg == JSRT_CRYPTO_ALG_AES_CTR) {
    JSValue counter_val = JS_GetPropertyStr(ctx, argv[0], "counter");
    if (JS_IsUndefined(counter_val)) {
      JS_FreeValue(ctx, counter_val);
      JS_FreeValue(ctx, key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "AES-CTR requires counter parameter");
      return create_rejected_promise(ctx, error);
    }

    // Get counter data
    jsrt_str_t counter;
    if (JS_IsException(jsrt_typed_array_data(ctx, counter_val, &counter))) {
      JS_FreeValue(ctx, counter_val);
      JS_FreeValue(ctx, key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Invalid counter parameter");
      return create_rejected_promise(ctx, error);
    }

    // Validate counter size (should be 16 bytes for AES)
    if (counter.length != 16) {
      JS_FreeValue(ctx, counter_val);
      JS_FreeValue(ctx, key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Counter must be 16 bytes");
      return create_rejected_promise(ctx, error);
    }

    // Get optional length parameter (counter length in bits)
    JSValue length_val = JS_GetPropertyStr(ctx, argv[0], "length");
    uint32_t counter_length_bits = 64;  // Default counter length
    if (!JS_IsUndefined(length_val)) {
      JS_ToUint32(ctx, &counter_length_bits, length_val);
    }
    JS_FreeValue(ctx, length_val);

    // Set up symmetric encryption parameters
    jsrt_symmetric_params_t* params = malloc(sizeof(jsrt_symmetric_params_t));
    params->algorithm = JSRT_SYMMETRIC_AES_CTR;
    params->key_data = key_data;
    params->key_length = key_data_size;
    params->params.ctr.counter = (uint8_t*)counter.start;
    params->params.ctr.counter_length = counter.length;
    params->params.ctr.length = counter_length_bits;

    // Perform encryption
    uint8_t* ciphertext_data;
    size_t ciphertext_size;
    int result = jsrt_crypto_aes_encrypt(params, plaintext.start, plaintext.length, &ciphertext_data, &ciphertext_size);

    // Clean up
    free(params);
    JS_FreeValue(ctx, key_data_val);
    JS_FreeValue(ctx, counter_val);

    if (result != 0) {
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Encryption operation failed");
      return create_rejected_promise(ctx, error);
    }

    // Create result ArrayBuffer
    JSValue result_buffer = JS_NewArrayBuffer(ctx, ciphertext_data, ciphertext_size, NULL, NULL, 0);
    return create_resolved_promise(ctx, result_buffer);
  }

  // RSA-OAEP encryption
  if (alg == JSRT_CRYPTO_ALG_RSA_OAEP) {
    // Get hash algorithm from algorithm object - can be either string or object with name property
    JSValue hash_val = JS_GetPropertyStr(ctx, argv[0], "hash");
    const char* hash_name = NULL;

    if (JS_IsString(hash_val)) {
      // Hash is a string like "SHA-256"
      hash_name = JS_ToCString(ctx, hash_val);
    } else {
      // Hash is an object with name property
      JSValue hash_name_val = JS_GetPropertyStr(ctx, hash_val, "name");
      hash_name = JS_ToCString(ctx, hash_name_val);
      JS_FreeValue(ctx, hash_name_val);
    }

    jsrt_rsa_hash_algorithm_t hash_alg = jsrt_crypto_parse_rsa_hash_algorithm(hash_name);
    if (hash_alg == JSRT_RSA_HASH_SHA1) {  // Use enum comparison instead of invalid value
      JS_FreeCString(ctx, hash_name);
      JS_FreeValue(ctx, hash_val);
      JS_FreeValue(ctx, key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Unsupported hash algorithm");
      return create_rejected_promise(ctx, error);
    }

    // Get optional label parameter
    JSValue label_val = JS_GetPropertyStr(ctx, argv[0], "label");
    jsrt_str_t label = {NULL, 0};

    if (!JS_IsUndefined(label_val) && !JS_IsNull(label_val)) {
      // label is optional - only fail silently if not a typed array
      jsrt_typed_array_data(ctx, label_val, &label);
    }

    // Get key type to determine if it's public or private key
    JSValue key_type_val = JS_GetPropertyStr(ctx, argv[1], "type");
    const char* key_type = JS_ToCString(ctx, key_type_val);

    // Create EVP_PKEY from stored DER data
    void* rsa_key = NULL;
    if (key_type && strcmp(key_type, "public") == 0) {
      rsa_key = jsrt_crypto_rsa_create_public_key_from_der(key_data, key_data_size);
    } else if (key_type && strcmp(key_type, "private") == 0) {
      rsa_key = jsrt_crypto_rsa_create_private_key_from_der(key_data, key_data_size);
    }

    JS_FreeCString(ctx, key_type);
    JS_FreeValue(ctx, key_type_val);

    if (!rsa_key) {
      JS_FreeValue(ctx, key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to load RSA key");
      return create_rejected_promise(ctx, error);
    }

    // Set up RSA parameters
    jsrt_rsa_params_t params = {0};
    params.algorithm = JSRT_RSA_OAEP;
    params.hash_algorithm = hash_alg;
    params.rsa_key = rsa_key;  // Use the actual EVP_PKEY
    params.params.oaep.label = (uint8_t*)label.start;
    params.params.oaep.label_length = label.length;

    // Perform RSA encryption
    uint8_t* ciphertext_data = NULL;
    size_t ciphertext_size = 0;
    int result = jsrt_crypto_rsa_encrypt(&params, plaintext.start, plaintext.length, &ciphertext_data, &ciphertext_size);

    // Cleanup
    JS_FreeCString(ctx, hash_name);
    JS_FreeValue(ctx, hash_val);
    JS_FreeValue(ctx, label_val);
    JS_FreeValue(ctx, key_data_val);

    // Free the created EVP_PKEY
    if (rsa_key) {
      void (*EVP_PKEY_free)(void*) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
      if (EVP_PKEY_free) {
        EVP_PKEY_free(rsa_key);
      }
    }

    if (result != 0 || !ciphertext_data) {
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "RSA encryption failed");
      return create_rejected_promise(ctx, error);
    }

    // Create result ArrayBuffer
    JSValue result_buffer = JS_NewArrayBuffer(ctx, ciphertext_data, ciphertext_size, jsrt_subtle_buf_free, NULL, 0);
    return create_resolved_promise(ctx, result_buffer);
  }

  // RSA-PKCS1-v1_5 encryption
  if (alg == JSRT_CRYPTO_ALG_RSA_PKCS1_V1_5) {
    // Create EVP_PKEY from DER-encoded key data
    void* rsa_key = jsrt_crypto_rsa_create_public_key_from_der(key_data, key_data_size);
    if (!rsa_key) {
      JS_FreeValue(ctx, key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Invalid RSA public key");
      return create_rejected_promise(ctx, error);
    }

    // Setup RSA parameters for PKCS1 v1.5
    jsrt_rsa_params_t params;
    params.algorithm = JSRT_RSA_PKCS1_V1_5;
    params.hash_algorithm = JSRT_RSA_HASH_SHA256;  // Default hash (not used for PKCS1 v1.5 encryption)
    params.rsa_key = rsa_key;

    // Perform RSA encryption
    uint8_t* ciphertext_data = NULL;
    size_t ciphertext_size = 0;
    int result = jsrt_crypto_rsa_encrypt(&params, plaintext.start, plaintext.length, &ciphertext_data, &ciphertext_size);

    // Cleanup
    JS_FreeValue(ctx, key_data_val);

    // Free the created EVP_PKEY
    if (rsa_key) {
#ifdef _WIN32
      // openssl_handle provided by crypto.h
#else
      // openssl_handle provided by crypto.h
#endif
      void (*EVP_PKEY_free)(void*) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
      if (EVP_PKEY_free) {
        EVP_PKEY_free(rsa_key);
      }
    }

    if (result != 0 || !ciphertext_data) {
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "RSA-PKCS1-v1_5 encryption failed");
      return create_rejected_promise(ctx, error);
    }

    // Return the ciphertext as ArrayBuffer
    JSValue result_buffer = JS_NewArrayBuffer(ctx, ciphertext_data, ciphertext_size, jsrt_subtle_buf_free, NULL, 0);
    return create_resolved_promise(ctx, result_buffer);
  }

  JS_FreeValue(ctx, key_data_val);
  JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Algorithm mode not yet implemented");
  return create_rejected_promise(ctx, error);
}

JSValue jsrt_subtle_decrypt(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 3) {
    JSValue error = jsrt_crypto_throw_error(ctx, "TypeError", "decrypt requires 3 arguments");
    return create_rejected_promise(ctx, error);
  }

  // Parse algorithm (first argument)
  jsrt_crypto_algorithm_t alg = jsrt_crypto_parse_algorithm(ctx, argv[0]);
  if (alg == JSRT_CRYPTO_ALG_UNKNOWN) {
    JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Unsupported algorithm");
    return create_rejected_promise(ctx, error);
  }

  if (!jsrt_crypto_is_algorithm_supported(alg)) {
    JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Algorithm not yet implemented");
    return create_rejected_promise(ctx, error);
  }

  // Validate that this is an encryption algorithm
  if (alg != JSRT_CRYPTO_ALG_AES_CBC && alg != JSRT_CRYPTO_ALG_AES_GCM && alg != JSRT_CRYPTO_ALG_AES_CTR &&
      alg != JSRT_CRYPTO_ALG_RSA_OAEP && alg != JSRT_CRYPTO_ALG_RSA_PKCS1_V1_5) {
    JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Algorithm not suitable for decryption");
    return create_rejected_promise(ctx, error);
  }

  // Get key data from CryptoKey object (second argument)
  JSValue key_data_val = JS_GetPropertyStr(ctx, argv[1], "__keyData");
  if (JS_IsUndefined(key_data_val)) {
    JS_FreeValue(ctx, key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Invalid CryptoKey object");
    return create_rejected_promise(ctx, error);
  }

  size_t key_data_size;
  uint8_t* key_data = JS_GetArrayBuffer(ctx, &key_data_size, key_data_val);
  if (!key_data) {
    JS_FreeValue(ctx, key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Invalid key data");
    return create_rejected_promise(ctx, error);
  }

  // Get ciphertext data (third argument) - accept ArrayBuffer / TypedArray / DataView uniformly
  jsrt_str_t ciphertext;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[2], &ciphertext))) {
    JS_FreeValue(ctx, key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "TypeError", "Data must be an ArrayBuffer or TypedArray");
    return create_rejected_promise(ctx, error);
  }

  // For AES-CBC, get IV from algorithm parameters
  if (alg == JSRT_CRYPTO_ALG_AES_CBC) {
    JSValue iv_val = JS_GetPropertyStr(ctx, argv[0], "iv");
    if (JS_IsUndefined(iv_val)) {
      JS_FreeValue(ctx, key_data_val);
      JS_FreeValue(ctx, iv_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "AES-CBC requires IV parameter");
      return create_rejected_promise(ctx, error);
    }

    jsrt_str_t iv;
    if (JS_IsException(jsrt_typed_array_data(ctx, iv_val, &iv))) {
      JS_FreeValue(ctx, key_data_val);
      JS_FreeValue(ctx, iv_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Invalid IV for AES-CBC");
      return create_rejected_promise(ctx, error);
    }

    if (iv.length != JSRT_AES_CBC_IV_SIZE) {
      JS_FreeValue(ctx, key_data_val);
      JS_FreeValue(ctx, iv_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Invalid IV for AES-CBC");
      return create_rejected_promise(ctx, error);
    }

    // Set up decryption parameters
    jsrt_symmetric_params_t* params = malloc(sizeof(jsrt_symmetric_params_t));
    if (!params) {
      JS_FreeValue(ctx, key_data_val);
      JS_FreeValue(ctx, iv_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Memory allocation failed");
      return create_rejected_promise(ctx, error);
    }

    params->algorithm = JSRT_SYMMETRIC_AES_CBC;
    params->key_data = key_data;
    params->key_length = key_data_size;
    params->params.cbc.iv = (uint8_t*)iv.start;
    params->params.cbc.iv_length = iv.length;

    // Perform decryption
    uint8_t* plaintext_data;
    size_t plaintext_size;
    int result = jsrt_crypto_aes_decrypt(params, ciphertext.start, ciphertext.length, &plaintext_data, &plaintext_size);

    // Clean up
    free(params);
    JS_FreeValue(ctx, key_data_val);
    JS_FreeValue(ctx, iv_val);

    if (result != 0) {
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Decryption operation failed");
      return create_rejected_promise(ctx, error);
    }

    // Create result ArrayBuffer
    JSValue result_buffer = JS_NewArrayBuffer(ctx, plaintext_data, plaintext_size, NULL, NULL, 0);
    return create_resolved_promise(ctx, result_buffer);
  }

  // For AES-GCM, get IV and optional additionalData from algorithm parameters
  if (alg == JSRT_CRYPTO_ALG_AES_GCM) {
    JSValue iv_val = JS_GetPropertyStr(ctx, argv[0], "iv");
    if (JS_IsUndefined(iv_val)) {
      JS_FreeValue(ctx, key_data_val);
      JS_FreeValue(ctx, iv_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "AES-GCM requires IV parameter");
      return create_rejected_promise(ctx, error);
    }

    jsrt_str_t iv;
    if (JS_IsException(jsrt_typed_array_data(ctx, iv_val, &iv))) {
      JS_FreeValue(ctx, key_data_val);
      JS_FreeValue(ctx, iv_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Invalid IV for AES-GCM");
      return create_rejected_promise(ctx, error);
    }

    // Get optional additionalData
    JSValue additionalData_val = JS_GetPropertyStr(ctx, argv[0], "additionalData");
    jsrt_str_t additional_data = {NULL, 0};

    if (!JS_IsUndefined(additionalData_val) && !JS_IsNull(additionalData_val)) {
      // additionalData is optional - only fail silently if not a typed array
      jsrt_typed_array_data(ctx, additionalData_val, &additional_data);
    }

    // Get optional tagLength (default to 16 bytes)
    JSValue tagLength_val = JS_GetPropertyStr(ctx, argv[0], "tagLength");
    uint32_t tag_length = JSRT_GCM_TAG_SIZE;  // Default 16 bytes
    if (!JS_IsUndefined(tagLength_val)) {
      JS_ToUint32(ctx, &tag_length, tagLength_val);
      if (tag_length < 12 || tag_length > 16 || tag_length % 4 != 0) {
        tag_length = JSRT_GCM_TAG_SIZE;  // Use default if invalid
      }
    }

    // Set up decryption parameters
    jsrt_symmetric_params_t* params = malloc(sizeof(jsrt_symmetric_params_t));
    if (!params) {
      JS_FreeValue(ctx, key_data_val);
      JS_FreeValue(ctx, iv_val);
      JS_FreeValue(ctx, additionalData_val);
      JS_FreeValue(ctx, tagLength_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Memory allocation failed");
      return create_rejected_promise(ctx, error);
    }

    params->algorithm = JSRT_SYMMETRIC_AES_GCM;
    params->key_data = key_data;
    params->key_length = key_data_size;
    params->params.gcm.iv = (uint8_t*)iv.start;
    params->params.gcm.iv_length = iv.length;
    params->params.gcm.additional_data = (uint8_t*)additional_data.start;
    params->params.gcm.additional_data_length = additional_data.length;
    params->params.gcm.tag_length = tag_length;

    // Perform decryption
    uint8_t* plaintext_data;
    size_t plaintext_size;
    int result = jsrt_crypto_aes_decrypt(params, ciphertext.start, ciphertext.length, &plaintext_data, &plaintext_size);

    // Clean up
    free(params);
    JS_FreeValue(ctx, key_data_val);
    JS_FreeValue(ctx, iv_val);
    JS_FreeValue(ctx, additionalData_val);
    JS_FreeValue(ctx, tagLength_val);

    if (result != 0) {
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Decryption operation failed");
      return create_rejected_promise(ctx, error);
    }

    // Create result ArrayBuffer
    JSValue result_buffer = JS_NewArrayBuffer(ctx, plaintext_data, plaintext_size, NULL, NULL, 0);
    return create_resolved_promise(ctx, result_buffer);
  }

  // For AES-CTR, get counter from algorithm parameters
  if (alg == JSRT_CRYPTO_ALG_AES_CTR) {
    JSValue counter_val = JS_GetPropertyStr(ctx, argv[0], "counter");
    if (JS_IsUndefined(counter_val)) {
      JS_FreeValue(ctx, counter_val);
      JS_FreeValue(ctx, key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "AES-CTR requires counter parameter");
      return create_rejected_promise(ctx, error);
    }

    // Get counter data
    jsrt_str_t counter;
    if (JS_IsException(jsrt_typed_array_data(ctx, counter_val, &counter))) {
      JS_FreeValue(ctx, counter_val);
      JS_FreeValue(ctx, key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Invalid counter parameter");
      return create_rejected_promise(ctx, error);
    }

    // Validate counter size (should be 16 bytes for AES)
    if (counter.length != 16) {
      JS_FreeValue(ctx, counter_val);
      JS_FreeValue(ctx, key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Counter must be 16 bytes");
      return create_rejected_promise(ctx, error);
    }

    // Get optional length parameter (counter length in bits)
    JSValue length_val = JS_GetPropertyStr(ctx, argv[0], "length");
    uint32_t counter_length_bits = 64;  // Default counter length
    if (!JS_IsUndefined(length_val)) {
      JS_ToUint32(ctx, &counter_length_bits, length_val);
    }
    JS_FreeValue(ctx, length_val);

    // Set up symmetric decryption parameters
    jsrt_symmetric_params_t* params = malloc(sizeof(jsrt_symmetric_params_t));
    params->algorithm = JSRT_SYMMETRIC_AES_CTR;
    params->key_data = key_data;
    params->key_length = key_data_size;
    params->params.ctr.counter = (uint8_t*)counter.start;
    params->params.ctr.counter_length = counter.length;
    params->params.ctr.length = counter_length_bits;

    // Perform decryption
    uint8_t* plaintext_data;
    size_t plaintext_size;
    int result = jsrt_crypto_aes_decrypt(params, ciphertext.start, ciphertext.length, &plaintext_data, &plaintext_size);

    // Clean up
    free(params);
    JS_FreeValue(ctx, key_data_val);
    JS_FreeValue(ctx, counter_val);

    if (result != 0) {
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Decryption operation failed");
      return create_rejected_promise(ctx, error);
    }

    // Create result ArrayBuffer
    JSValue result_buffer = JS_NewArrayBuffer(ctx, plaintext_data, plaintext_size, NULL, NULL, 0);
    return create_resolved_promise(ctx, result_buffer);
  }

  // RSA-OAEP decryption
  if (alg == JSRT_CRYPTO_ALG_RSA_OAEP) {
    // Get hash algorithm from algorithm object - can be either string or object with name property
    JSValue hash_val = JS_GetPropertyStr(ctx, argv[0], "hash");
    const char* hash_name = NULL;

    if (JS_IsString(hash_val)) {
      // Hash is a string like "SHA-256"
      hash_name = JS_ToCString(ctx, hash_val);
    } else {
      // Hash is an object with name property
      JSValue hash_name_val = JS_GetPropertyStr(ctx, hash_val, "name");
      hash_name = JS_ToCString(ctx, hash_name_val);
      JS_FreeValue(ctx, hash_name_val);
    }

    jsrt_rsa_hash_algorithm_t hash_alg = jsrt_crypto_parse_rsa_hash_algorithm(hash_name);
    if (hash_alg == JSRT_RSA_HASH_SHA1) {  // Use enum comparison instead of invalid value
      JS_FreeCString(ctx, hash_name);
      JS_FreeValue(ctx, hash_val);
      JS_FreeValue(ctx, key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Unsupported hash algorithm");
      return create_rejected_promise(ctx, error);
    }

    // Get optional label parameter
    JSValue label_val = JS_GetPropertyStr(ctx, argv[0], "label");
    jsrt_str_t label = {NULL, 0};

    if (!JS_IsUndefined(label_val) && !JS_IsNull(label_val)) {
      // label is optional - only fail silently if not a typed array
      jsrt_typed_array_data(ctx, label_val, &label);
    }

    // Get key type to determine if it's public or private key
    JSValue key_type_val = JS_GetPropertyStr(ctx, argv[1], "type");
    const char* key_type = JS_ToCString(ctx, key_type_val);

    // Create EVP_PKEY from stored DER data
    void* rsa_key = NULL;
    if (key_type && strcmp(key_type, "public") == 0) {
      rsa_key = jsrt_crypto_rsa_create_public_key_from_der(key_data, key_data_size);
    } else if (key_type && strcmp(key_type, "private") == 0) {
      rsa_key = jsrt_crypto_rsa_create_private_key_from_der(key_data, key_data_size);
    }

    JS_FreeCString(ctx, key_type);
    JS_FreeValue(ctx, key_type_val);

    if (!rsa_key) {
      JS_FreeValue(ctx, key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to load RSA key");
      return create_rejected_promise(ctx, error);
    }

    // Set up RSA parameters
    jsrt_rsa_params_t params = {0};
    params.algorithm = JSRT_RSA_OAEP;
    params.hash_algorithm = hash_alg;
    params.rsa_key = rsa_key;  // Use the actual EVP_PKEY
    params.params.oaep.label = (uint8_t*)label.start;
    params.params.oaep.label_length = label.length;

    // Perform RSA decryption
    uint8_t* plaintext_data = NULL;
    size_t plaintext_size = 0;
    int result = jsrt_crypto_rsa_decrypt(&params, ciphertext.start, ciphertext.length, &plaintext_data, &plaintext_size);

    // Cleanup
    JS_FreeCString(ctx, hash_name);
    JS_FreeValue(ctx, hash_val);
    JS_FreeValue(ctx, label_val);
    JS_FreeValue(ctx, key_data_val);

    // Free the created EVP_PKEY
    if (rsa_key) {
      void (*EVP_PKEY_free)(void*) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
      if (EVP_PKEY_free) {
        EVP_PKEY_free(rsa_key);
      }
    }

    if (result != 0 || !plaintext_data) {
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "RSA decryption failed");
      return create_rejected_promise(ctx, error);
    }

    // Create result ArrayBuffer
    JSValue result_buffer = JS_NewArrayBuffer(ctx, plaintext_data, plaintext_size, jsrt_subtle_buf_free, NULL, 0);
    return create_resolved_promise(ctx, result_buffer);
  }

  // RSA-PKCS1-v1_5 decryption
  if (alg == JSRT_CRYPTO_ALG_RSA_PKCS1_V1_5) {
    // Create EVP_PKEY from DER-encoded key data
    void* rsa_key = jsrt_crypto_rsa_create_private_key_from_der(key_data, key_data_size);
    if (!rsa_key) {
      JS_FreeValue(ctx, key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Invalid RSA private key");
      return create_rejected_promise(ctx, error);
    }

    // Setup RSA parameters for PKCS1 v1.5
    jsrt_rsa_params_t params;
    params.algorithm = JSRT_RSA_PKCS1_V1_5;
    params.hash_algorithm = JSRT_RSA_HASH_SHA256;  // Default hash (not used for PKCS1 v1.5 encryption)
    params.rsa_key = rsa_key;

    // Perform RSA decryption
    uint8_t* plaintext_data = NULL;
    size_t plaintext_size = 0;
    int result = jsrt_crypto_rsa_decrypt(&params, ciphertext.start, ciphertext.length, &plaintext_data, &plaintext_size);

    // Cleanup
    JS_FreeValue(ctx, key_data_val);

    // Free the created EVP_PKEY
    if (rsa_key) {
#ifdef _WIN32
      // openssl_handle provided by crypto.h
#else
      // openssl_handle provided by crypto.h
#endif
      void (*EVP_PKEY_free)(void*) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
      if (EVP_PKEY_free) {
        EVP_PKEY_free(rsa_key);
      }
    }

    if (result != 0 || !plaintext_data) {
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "RSA-PKCS1-v1_5 decryption failed");
      return create_rejected_promise(ctx, error);
    }

    // Create result ArrayBuffer
    JSValue result_buffer = JS_NewArrayBuffer(ctx, plaintext_data, plaintext_size, jsrt_subtle_buf_free, NULL, 0);
    return create_resolved_promise(ctx, result_buffer);
  }

  JS_FreeValue(ctx, key_data_val);
  JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Algorithm mode not yet implemented");
  return create_rejected_promise(ctx, error);
}

JSValue jsrt_subtle_sign(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_Debug("JSRT_Crypto_Subtle: jsrt_subtle_sign called with %d arguments", argc);

  if (argc < 3) {
    JSValue error = jsrt_crypto_throw_error(ctx, "TypeError", "sign requires 3 arguments");
    return create_rejected_promise(ctx, error);
  }

  // Parse algorithm (first argument)
  jsrt_crypto_algorithm_t alg = jsrt_crypto_parse_algorithm(ctx, argv[0]);
  JSRT_Debug("JSRT_Crypto_Subtle: Parsed algorithm: %d", alg);
  if (alg == JSRT_CRYPTO_ALG_UNKNOWN) {
    JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Unsupported algorithm");
    return create_rejected_promise(ctx, error);
  }

  if (!jsrt_crypto_is_algorithm_supported(alg)) {
    JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Algorithm not yet implemented");
    return create_rejected_promise(ctx, error);
  }

  // Validate that this is a signing algorithm
  if (alg != JSRT_CRYPTO_ALG_HMAC && alg != JSRT_CRYPTO_ALG_RSASSA_PKCS1_V1_5 && alg != JSRT_CRYPTO_ALG_RSA_PSS &&
      alg != JSRT_CRYPTO_ALG_ECDSA) {
    JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Algorithm not suitable for signing");
    return create_rejected_promise(ctx, error);
  }

  // Get key data from CryptoKey object (second argument)
  JSValue key_data_val = JS_GetPropertyStr(ctx, argv[1], "__keyData");
  if (JS_IsUndefined(key_data_val)) {
    JS_FreeValue(ctx, key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Invalid CryptoKey object");
    return create_rejected_promise(ctx, error);
  }

  size_t key_data_size;
  uint8_t* key_data = JS_GetArrayBuffer(ctx, &key_data_size, key_data_val);
  if (!key_data) {
    JS_FreeValue(ctx, key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Invalid key data");
    return create_rejected_promise(ctx, error);
  }

  // Get data to sign - accept ArrayBuffer / TypedArray / DataView uniformly
  jsrt_str_t data;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[2], &data))) {
    JS_FreeValue(ctx, key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "TypeError", "Data must be an ArrayBuffer or TypedArray");
    return create_rejected_promise(ctx, error);
  }

  // For HMAC, get hash algorithm from the key's algorithm
  if (alg == JSRT_CRYPTO_ALG_HMAC) {
    JSValue key_algorithm_val = JS_GetPropertyStr(ctx, argv[1], "algorithm");
    JSValue hash_val = JS_GetPropertyStr(ctx, key_algorithm_val, "hash");

    const char* hash_name = JS_ToCString(ctx, hash_val);
    if (!hash_name) {
      JS_FreeValue(ctx, key_data_val);
      JS_FreeValue(ctx, key_algorithm_val);
      JS_FreeValue(ctx, hash_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Invalid hash algorithm for HMAC");
      return create_rejected_promise(ctx, error);
    }

    jsrt_hmac_algorithm_t hmac_alg = jsrt_crypto_parse_hmac_algorithm(hash_name);
    JS_FreeCString(ctx, hash_name);
    JS_FreeValue(ctx, hash_val);
    JS_FreeValue(ctx, key_algorithm_val);

    // Set up HMAC parameters
    jsrt_hmac_params_t* params = malloc(sizeof(jsrt_hmac_params_t));
    if (!params) {
      JS_FreeValue(ctx, key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Memory allocation failed");
      return create_rejected_promise(ctx, error);
    }

    params->algorithm = hmac_alg;
    params->key_data = key_data;
    params->key_length = key_data_size;

    // Perform HMAC signing
    uint8_t* signature_data;
    size_t signature_size;
    int result = jsrt_crypto_hmac_sign(params, data.start, data.length, &signature_data, &signature_size);

    // Clean up
    free(params);
    JS_FreeValue(ctx, key_data_val);

    if (result != 0) {
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "HMAC signing failed");
      return create_rejected_promise(ctx, error);
    }

    // Create result ArrayBuffer
    JSValue result_buffer = JS_NewArrayBuffer(ctx, signature_data, signature_size, NULL, NULL, 0);
    return create_resolved_promise(ctx, result_buffer);
  }

  // RSA signature
  if (alg == JSRT_CRYPTO_ALG_RSASSA_PKCS1_V1_5) {
    JSRT_Debug("JSRT_Crypto_Subtle: Starting RSA signature for RSASSA-PKCS1-v1_5");

    // Create RSA key from DER-encoded key data
    void* rsa_private_key = jsrt_crypto_rsa_create_private_key_from_der(key_data, key_data_size);
    if (!rsa_private_key) {
      JSRT_Debug("JSRT_Crypto_Subtle: Failed to create RSA private key from DER data");
      JS_FreeValue(ctx, key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to create RSA private key");
      return create_rejected_promise(ctx, error);
    }

    JSRT_Debug("JSRT_Crypto_Subtle: RSA private key created successfully");

    // Set up RSA signature parameters
    jsrt_rsa_params_t params;
    params.algorithm = JSRT_RSASSA_PKCS1_V1_5;
    params.rsa_key = rsa_private_key;
    params.hash_algorithm = JSRT_RSA_HASH_SHA256;  // Default to SHA-256

    // Perform RSA signature
    uint8_t* signature_data = NULL;
    size_t signature_size = 0;
    int sign_result = jsrt_crypto_rsa_sign(&params, data.start, data.length, &signature_data, &signature_size);

    // Cleanup the RSA key
    if (rsa_private_key) {
      // Note: Need to add proper OpenSSL EVP_PKEY_free here

      void (*EVP_PKEY_free)(void* pkey) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
      if (EVP_PKEY_free) {
        EVP_PKEY_free(rsa_private_key);
      }
    }

    JS_FreeValue(ctx, key_data_val);

    if (sign_result != 0 || !signature_data) {
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "RSA signature failed");
      return create_rejected_promise(ctx, error);
    }

    // Create result ArrayBuffer
    JSValue result_buffer = JS_NewArrayBuffer(ctx, signature_data, signature_size, jsrt_subtle_buf_free, NULL, 0);
    return create_resolved_promise(ctx, result_buffer);
  }

  // RSA-PSS signature
  if (alg == JSRT_CRYPTO_ALG_RSA_PSS) {
    JSRT_Debug("JSRT_Crypto_Subtle: Starting RSA signature for RSA-PSS");

    // Create RSA key from DER-encoded key data
    void* rsa_private_key = jsrt_crypto_rsa_create_private_key_from_der(key_data, key_data_size);
    if (!rsa_private_key) {
      JSRT_Debug("JSRT_Crypto_Subtle: Failed to create RSA private key from DER data");
      JS_FreeValue(ctx, key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to create RSA private key");
      return create_rejected_promise(ctx, error);
    }

    JSRT_Debug("JSRT_Crypto_Subtle: RSA private key created successfully");

    // Set up RSA-PSS signature parameters
    jsrt_rsa_params_t params;
    params.algorithm = JSRT_RSA_PSS;
    params.rsa_key = rsa_private_key;
    params.hash_algorithm = JSRT_RSA_HASH_SHA256;  // Default to SHA-256

    // Parse salt length from algorithm if provided
    params.params.pss.salt_length = 0;  // Default to digest length
    JSValue salt_length_val = JS_GetPropertyStr(ctx, argv[0], "saltLength");
    if (!JS_IsUndefined(salt_length_val)) {
      uint32_t salt_length;
      if (JS_ToUint32(ctx, &salt_length, salt_length_val) == 0) {
        params.params.pss.salt_length = salt_length;
        JSRT_Debug("JSRT_Crypto_Subtle: RSA-PSS salt_length=%zu", params.params.pss.salt_length);
      }
    }
    JS_FreeValue(ctx, salt_length_val);

    // Perform RSA-PSS signature
    uint8_t* signature_data = NULL;
    size_t signature_size = 0;
    int sign_result = jsrt_crypto_rsa_sign(&params, data.start, data.length, &signature_data, &signature_size);

    // Cleanup the RSA key
    if (rsa_private_key) {
      void (*EVP_PKEY_free)(void* pkey) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
      if (EVP_PKEY_free) {
        EVP_PKEY_free(rsa_private_key);
      }
    }

    JS_FreeValue(ctx, key_data_val);

    if (sign_result != 0 || !signature_data) {
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "RSA-PSS signature failed");
      return create_rejected_promise(ctx, error);
    }

    // Create result ArrayBuffer
    JSValue result_buffer = JS_NewArrayBuffer(ctx, signature_data, signature_size, NULL, NULL, 0);
    return create_resolved_promise(ctx, result_buffer);
  }

  // ECDSA signature
  if (alg == JSRT_CRYPTO_ALG_ECDSA) {
    JSRT_Debug("JSRT_Crypto_Subtle: Starting ECDSA signature");

    // Create EC key from DER-encoded key data
    const unsigned char* key_ptr = key_data;
    void* ec_private_key = NULL;

    void* (*d2i_AutoPrivateKey)(void** a, const unsigned char** pp, long length) =
        JSRT_DLSYM(openssl_handle, "d2i_AutoPrivateKey");
    if (d2i_AutoPrivateKey) {
      ec_private_key = d2i_AutoPrivateKey(NULL, &key_ptr, key_data_size);
    }

    if (!ec_private_key) {
      JSRT_Debug("JSRT_Crypto_Subtle: Failed to create EC private key from DER data");
      JS_FreeValue(ctx, key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to create EC private key");
      return create_rejected_promise(ctx, error);
    }

    // Get hash algorithm from parameters
    JSValue hash_val = JS_GetPropertyStr(ctx, argv[0], "hash");
    const char* hash_name = JS_ToCString(ctx, hash_val);
    bool hash_name_allocated = (hash_name != NULL);
    if (!hash_name) {
      hash_name = "SHA-256";  // Default
    }

    // Setup ECDSA parameters
    jsrt_ecdsa_sign_params_t ecdsa_params;
    ecdsa_params.hash = hash_name;

    // Perform ECDSA signature
    JSValue signature_result = jsrt_ec_sign(ctx, ec_private_key, data.start, data.length, &ecdsa_params);

    // Cleanup
    if (hash_name_allocated) {
      JS_FreeCString(ctx, hash_name);
    }
    JS_FreeValue(ctx, hash_val);

    // Free the EC key
    if (ec_private_key) {
      jsrt_evp_pkey_free_wrapper(ec_private_key);
    }

    JS_FreeValue(ctx, key_data_val);

    if (JS_IsException(signature_result)) {
      return create_rejected_promise(ctx, signature_result);
    }

    return create_resolved_promise(ctx, signature_result);
  }

  JS_FreeValue(ctx, key_data_val);
  JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Algorithm mode not yet implemented");
  return create_rejected_promise(ctx, error);
}

JSValue jsrt_subtle_verify(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 4) {
    JSValue error = jsrt_crypto_throw_error(ctx, "TypeError", "verify requires 4 arguments");
    return create_rejected_promise(ctx, error);
  }

  // Parse algorithm (first argument)
  jsrt_crypto_algorithm_t alg = jsrt_crypto_parse_algorithm(ctx, argv[0]);
  if (alg == JSRT_CRYPTO_ALG_UNKNOWN) {
    JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Unsupported algorithm");
    return create_rejected_promise(ctx, error);
  }

  if (!jsrt_crypto_is_algorithm_supported(alg)) {
    JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Algorithm not yet implemented");
    return create_rejected_promise(ctx, error);
  }

  // Validate that this is a verification algorithm
  if (alg != JSRT_CRYPTO_ALG_HMAC && alg != JSRT_CRYPTO_ALG_RSASSA_PKCS1_V1_5 && alg != JSRT_CRYPTO_ALG_RSA_PSS &&
      alg != JSRT_CRYPTO_ALG_ECDSA) {
    JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Algorithm not suitable for verification");
    return create_rejected_promise(ctx, error);
  }

  // Get key data from CryptoKey object (second argument)
  JSValue key_data_val = JS_GetPropertyStr(ctx, argv[1], "__keyData");
  if (JS_IsUndefined(key_data_val)) {
    JS_FreeValue(ctx, key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Invalid CryptoKey object");
    return create_rejected_promise(ctx, error);
  }

  size_t key_data_size;
  uint8_t* key_data = JS_GetArrayBuffer(ctx, &key_data_size, key_data_val);
  if (!key_data) {
    JS_FreeValue(ctx, key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Invalid key data");
    return create_rejected_promise(ctx, error);
  }

  // Get signature to verify - accept ArrayBuffer / TypedArray / DataView uniformly (third argument)
  jsrt_str_t signature;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[2], &signature))) {
    JS_FreeValue(ctx, key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "TypeError", "Signature must be an ArrayBuffer or TypedArray");
    return create_rejected_promise(ctx, error);
  }

  // Get data to verify - accept ArrayBuffer / TypedArray / DataView uniformly (fourth argument)
  jsrt_str_t data;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[3], &data))) {
    JS_FreeValue(ctx, key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "TypeError", "Data must be an ArrayBuffer or TypedArray");
    return create_rejected_promise(ctx, error);
  }

  // For HMAC, get hash algorithm from the key's algorithm
  if (alg == JSRT_CRYPTO_ALG_HMAC) {
    JSValue key_algorithm_val = JS_GetPropertyStr(ctx, argv[1], "algorithm");
    JSValue hash_val = JS_GetPropertyStr(ctx, key_algorithm_val, "hash");

    const char* hash_name = JS_ToCString(ctx, hash_val);
    if (!hash_name) {
      JS_FreeValue(ctx, key_data_val);
      JS_FreeValue(ctx, key_algorithm_val);
      JS_FreeValue(ctx, hash_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Invalid hash algorithm for HMAC");
      return create_rejected_promise(ctx, error);
    }

    jsrt_hmac_algorithm_t hmac_alg = jsrt_crypto_parse_hmac_algorithm(hash_name);
    JS_FreeCString(ctx, hash_name);
    JS_FreeValue(ctx, hash_val);
    JS_FreeValue(ctx, key_algorithm_val);

    // Set up HMAC parameters
    jsrt_hmac_params_t* params = malloc(sizeof(jsrt_hmac_params_t));
    if (!params) {
      JS_FreeValue(ctx, key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Memory allocation failed");
      return create_rejected_promise(ctx, error);
    }

    params->algorithm = hmac_alg;
    params->key_data = key_data;
    params->key_length = key_data_size;

    // Perform HMAC verification
    bool verification_result = jsrt_crypto_hmac_verify(params, data.start, data.length, signature.start, signature.length);

    // Clean up
    free(params);
    JS_FreeValue(ctx, key_data_val);

    // Return verification result as boolean
    JSValue result_bool = JS_NewBool(ctx, verification_result);
    return create_resolved_promise(ctx, result_bool);
  }

  // RSA signature verification
  if (alg == JSRT_CRYPTO_ALG_RSASSA_PKCS1_V1_5) {
    // Create RSA key from DER-encoded key data
    void* rsa_public_key = jsrt_crypto_rsa_create_public_key_from_der(key_data, key_data_size);
    if (!rsa_public_key) {
      JS_FreeValue(ctx, key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to create RSA public key");
      return create_rejected_promise(ctx, error);
    }

    // Set up RSA verification parameters
    jsrt_rsa_params_t params;
    params.algorithm = JSRT_RSASSA_PKCS1_V1_5;
    params.rsa_key = rsa_public_key;
    params.hash_algorithm = JSRT_RSA_HASH_SHA256;  // Default to SHA-256

    // Perform RSA signature verification
    bool verification_result = jsrt_crypto_rsa_verify(&params, data.start, data.length, signature.start, signature.length);

    // Cleanup the RSA key
    if (rsa_public_key) {
      void (*EVP_PKEY_free)(void* pkey) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
      if (EVP_PKEY_free) {
        EVP_PKEY_free(rsa_public_key);
      }
    }

    JS_FreeValue(ctx, key_data_val);

    // Return verification result as boolean
    JSValue result_bool = JS_NewBool(ctx, verification_result);
    return create_resolved_promise(ctx, result_bool);
  }

  // RSA-PSS signature verification
  if (alg == JSRT_CRYPTO_ALG_RSA_PSS) {
    JSRT_Debug("JSRT_Crypto_Subtle: Starting RSA verification for RSA-PSS");

    // Create RSA key from DER-encoded key data
    void* rsa_public_key = jsrt_crypto_rsa_create_public_key_from_der(key_data, key_data_size);
    if (!rsa_public_key) {
      JS_FreeValue(ctx, key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to create RSA public key");
      return create_rejected_promise(ctx, error);
    }

    // Set up RSA-PSS verification parameters
    jsrt_rsa_params_t params;
    params.algorithm = JSRT_RSA_PSS;
    params.rsa_key = rsa_public_key;
    params.hash_algorithm = JSRT_RSA_HASH_SHA256;  // Default to SHA-256

    // Parse salt length from algorithm if provided
    params.params.pss.salt_length = 0;  // Default to digest length
    JSValue salt_length_val = JS_GetPropertyStr(ctx, argv[0], "saltLength");
    if (!JS_IsUndefined(salt_length_val)) {
      uint32_t salt_length;
      if (JS_ToUint32(ctx, &salt_length, salt_length_val) == 0) {
        params.params.pss.salt_length = salt_length;
        JSRT_Debug("JSRT_Crypto_Subtle: RSA-PSS salt_length=%zu", params.params.pss.salt_length);
      }
    }
    JS_FreeValue(ctx, salt_length_val);

    // Perform RSA-PSS signature verification
    bool verification_result = jsrt_crypto_rsa_verify(&params, data.start, data.length, signature.start, signature.length);

    // Cleanup the RSA key
    if (rsa_public_key) {
      void (*EVP_PKEY_free)(void* pkey) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
      if (EVP_PKEY_free) {
        EVP_PKEY_free(rsa_public_key);
      }
    }

    JS_FreeValue(ctx, key_data_val);

    // Return verification result as boolean
    JSValue result_bool = JS_NewBool(ctx, verification_result);
    return create_resolved_promise(ctx, result_bool);
  }

  // ECDSA verification
  if (alg == JSRT_CRYPTO_ALG_ECDSA) {
    JSRT_Debug("JSRT_Crypto_Subtle: Starting ECDSA verification");

    // Create EC key from DER-encoded key data (public key)
    const unsigned char* key_ptr = key_data;
    void* ec_public_key = NULL;

    void* (*d2i_PUBKEY)(void** a, const unsigned char** pp, long length) = JSRT_DLSYM(openssl_handle, "d2i_PUBKEY");
    if (d2i_PUBKEY) {
      ec_public_key = d2i_PUBKEY(NULL, &key_ptr, key_data_size);
    }

    if (!ec_public_key) {
      JSRT_Debug("JSRT_Crypto_Subtle: Failed to create EC public key from DER data");
      JS_FreeValue(ctx, key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to create EC public key");
      return create_rejected_promise(ctx, error);
    }

    // Get hash algorithm from parameters
    JSValue hash_val = JS_GetPropertyStr(ctx, argv[0], "hash");
    const char* hash_name = JS_ToCString(ctx, hash_val);
    bool hash_name_allocated = (hash_name != NULL);
    if (!hash_name) {
      hash_name = "SHA-256";  // Default
    }

    // Setup ECDSA parameters
    jsrt_ecdsa_sign_params_t ecdsa_params;
    ecdsa_params.hash = hash_name;

    // Perform ECDSA verification
    JSValue verify_result =
        jsrt_ec_verify(ctx, ec_public_key, signature.start, signature.length, data.start, data.length, &ecdsa_params);

    // Cleanup
    if (hash_name_allocated) {
      JS_FreeCString(ctx, hash_name);
    }
    JS_FreeValue(ctx, hash_val);

    // Free the EC key
    if (ec_public_key) {
      jsrt_evp_pkey_free_wrapper(ec_public_key);
    }

    JS_FreeValue(ctx, key_data_val);

    if (JS_IsException(verify_result)) {
      return create_rejected_promise(ctx, verify_result);
    }

    return create_resolved_promise(ctx, verify_result);
  }

  JS_FreeValue(ctx, key_data_val);
  JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Algorithm mode not yet implemented");
  return create_rejected_promise(ctx, error);
}

JSValue jsrt_subtle_generateKey(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 3) {
    JSValue error = jsrt_crypto_throw_error(ctx, "TypeError", "generateKey requires 3 arguments");
    return create_rejected_promise(ctx, error);
  }

  // Parse algorithm (first argument)
  jsrt_crypto_algorithm_t alg = jsrt_crypto_parse_algorithm(ctx, argv[0]);
  if (alg == JSRT_CRYPTO_ALG_UNKNOWN) {
    JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Unsupported algorithm");
    return create_rejected_promise(ctx, error);
  }

  // Parse extractable (second argument)
  bool extractable = JS_ToBool(ctx, argv[1]);

  // Parse keyUsages (third argument) - for now we just validate it's an array
  if (!JS_IsArray(ctx, argv[2])) {
    JSValue error = jsrt_crypto_throw_error(ctx, "TypeError", "keyUsages must be an array");
    return create_rejected_promise(ctx, error);
  }

  // Generate key based on algorithm
  if (alg == JSRT_CRYPTO_ALG_AES_CBC || alg == JSRT_CRYPTO_ALG_AES_GCM || alg == JSRT_CRYPTO_ALG_AES_CTR) {
    // Get key length from algorithm object
    JSValue length_val = JS_GetPropertyStr(ctx, argv[0], "length");
    int32_t key_length_bits = 256;  // Default to AES-256
    if (!JS_IsUndefined(length_val)) {
      JS_ToInt32(ctx, &key_length_bits, length_val);
    }
    JS_FreeValue(ctx, length_val);

    // Validate key length
    if (key_length_bits != 128 && key_length_bits != 192 && key_length_bits != 256) {
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Invalid AES key length");
      return create_rejected_promise(ctx, error);
    }

    // Generate the key
    uint8_t* key_data;
    size_t key_data_length;
    if (jsrt_crypto_generate_aes_key(key_length_bits, &key_data, &key_data_length) != 0) {
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to generate AES key");
      return create_rejected_promise(ctx, error);
    }

    // Create CryptoKey object with the raw key data
    JSValue key_obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, key_obj, "type", JS_NewString(ctx, "secret"));
    JS_SetPropertyStr(ctx, key_obj, "extractable", JS_NewBool(ctx, extractable));
    JS_SetPropertyStr(ctx, key_obj, "algorithm", JS_DupValue(ctx, argv[0]));
    JS_SetPropertyStr(ctx, key_obj, "usages", JS_DupValue(ctx, argv[2]));

    // Store the key data as an internal property (ArrayBuffer)
    JSValue key_buffer = JS_NewArrayBuffer(ctx, key_data, key_data_length, NULL, NULL, 0);
    JS_SetPropertyStr(ctx, key_obj, "__keyData", key_buffer);

    return create_resolved_promise(ctx, key_obj);
  }

  // Generate HMAC key
  if (alg == JSRT_CRYPTO_ALG_HMAC) {
    // Get hash algorithm from algorithm object
    JSValue hash_val = JS_GetPropertyStr(ctx, argv[0], "hash");
    if (JS_IsUndefined(hash_val)) {
      JS_FreeValue(ctx, hash_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "HMAC requires hash parameter");
      return create_rejected_promise(ctx, error);
    }

    // Parse hash algorithm
    const char* hash_name = JS_ToCString(ctx, hash_val);
    if (!hash_name) {
      JS_FreeValue(ctx, hash_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Invalid hash algorithm for HMAC");
      return create_rejected_promise(ctx, error);
    }

    jsrt_hmac_algorithm_t hmac_alg = jsrt_crypto_parse_hmac_algorithm(hash_name);
    JS_FreeCString(ctx, hash_name);
    JS_FreeValue(ctx, hash_val);

    if (!jsrt_crypto_is_hmac_algorithm_supported(hmac_alg)) {
      JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "HMAC hash algorithm not supported");
      return create_rejected_promise(ctx, error);
    }

    // Generate the HMAC key
    uint8_t* key_data;
    size_t key_data_length;
    if (jsrt_crypto_generate_hmac_key(hmac_alg, &key_data, &key_data_length) != 0) {
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to generate HMAC key");
      return create_rejected_promise(ctx, error);
    }

    // Create CryptoKey object with the raw key data
    JSValue key_obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, key_obj, "type", JS_NewString(ctx, "secret"));
    JS_SetPropertyStr(ctx, key_obj, "extractable", JS_NewBool(ctx, extractable));
    JS_SetPropertyStr(ctx, key_obj, "algorithm", JS_DupValue(ctx, argv[0]));
    JS_SetPropertyStr(ctx, key_obj, "usages", JS_DupValue(ctx, argv[2]));

    // Store the raw key data as ArrayBuffer
    JSValue key_data_buffer = JS_NewArrayBuffer(ctx, key_data, key_data_length, NULL, NULL, 0);
    JS_SetPropertyStr(ctx, key_obj, "__keyData", key_data_buffer);

    return create_resolved_promise(ctx, key_obj);
  }

  // RSA key generation
  if (alg == JSRT_CRYPTO_ALG_RSA_OAEP || alg == JSRT_CRYPTO_ALG_RSA_PKCS1_V1_5 || alg == JSRT_CRYPTO_ALG_RSA_PSS ||
      alg == JSRT_CRYPTO_ALG_RSASSA_PKCS1_V1_5) {
    // Get modulus length from algorithm object
    JSValue modulus_length_val = JS_GetPropertyStr(ctx, argv[0], "modulusLength");
    int32_t modulus_length = 2048;  // Default to 2048 bits
    if (!JS_IsUndefined(modulus_length_val)) {
      JS_ToInt32(ctx, &modulus_length, modulus_length_val);
    }
    JS_FreeValue(ctx, modulus_length_val);

    // Validate modulus length
    if (modulus_length < 1024 || modulus_length > 4096) {
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Invalid RSA key length");
      return create_rejected_promise(ctx, error);
    }

    // Get public exponent
    JSValue public_exponent_val = JS_GetPropertyStr(ctx, argv[0], "publicExponent");
    uint32_t public_exponent = 65537;  // Default to F4 (0x010001)
    if (!JS_IsUndefined(public_exponent_val)) {
      // Handle Uint8Array / ArrayBuffer / TypedArray public exponent
      jsrt_str_t exp;
      if (!JS_IsException(jsrt_typed_array_data(ctx, public_exponent_val, &exp)) && exp.length <= 4) {
        public_exponent = 0;
        for (size_t i = 0; i < exp.length; i++) {
          public_exponent = (public_exponent << 8) | exp.start[i];
        }
      }
    }
    JS_FreeValue(ctx, public_exponent_val);

    // Get hash algorithm - can be either string or object with name property
    JSValue hash_val = JS_GetPropertyStr(ctx, argv[0], "hash");
    const char* hash_name = NULL;

    if (JS_IsString(hash_val)) {
      // Hash is a string like "SHA-256"
      hash_name = JS_ToCString(ctx, hash_val);
    } else {
      // Hash is an object with name property
      JSValue hash_name_val = JS_GetPropertyStr(ctx, hash_val, "name");
      hash_name = JS_ToCString(ctx, hash_name_val);
      JS_FreeValue(ctx, hash_name_val);
    }

    jsrt_rsa_hash_algorithm_t hash_alg = jsrt_crypto_parse_rsa_hash_algorithm(hash_name);
    // For now, we support SHA-256, SHA-384, and SHA-512. SHA-1 is not secure.
    if (hash_alg == JSRT_RSA_HASH_SHA1) {
      JS_FreeCString(ctx, hash_name);
      JS_FreeValue(ctx, hash_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "SHA-1 is not supported for RSA operations");
      return create_rejected_promise(ctx, error);
    }

    // Generate RSA key pair
    jsrt_rsa_keypair_t* keypair = NULL;
    int result = jsrt_crypto_generate_rsa_keypair(modulus_length, public_exponent, hash_alg, &keypair);

    JS_FreeCString(ctx, hash_name);
    JS_FreeValue(ctx, hash_val);

    if (result != 0 || !keypair) {
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to generate RSA key pair");
      return create_rejected_promise(ctx, error);
    }

    // Extract public and private key data
    uint8_t *public_key_data = NULL, *private_key_data = NULL;
    size_t public_key_size = 0, private_key_size = 0;

    if (jsrt_crypto_rsa_extract_public_key_data(keypair->public_key, &public_key_data, &public_key_size) != 0 ||
        jsrt_crypto_rsa_extract_private_key_data(keypair->private_key, &private_key_data, &private_key_size) != 0) {
      jsrt_crypto_rsa_keypair_free(keypair);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to extract RSA key data");
      return create_rejected_promise(ctx, error);
    }

    // Create CryptoKeyPair object
    JSValue keypair_obj = JS_NewObject(ctx);

    // Create public key object
    JSValue public_key_obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, public_key_obj, "type", JS_NewString(ctx, "public"));
    JS_SetPropertyStr(ctx, public_key_obj, "extractable", JS_NewBool(ctx, true));  // Public keys are always extractable
    JS_SetPropertyStr(ctx, public_key_obj, "usages", JS_DupValue(ctx, argv[2]));

    // Set algorithm info for public key
    JSValue public_alg_obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, public_alg_obj, "name", JS_NewString(ctx, jsrt_crypto_algorithm_to_string(alg)));
    JS_SetPropertyStr(ctx, public_alg_obj, "modulusLength", JS_NewInt32(ctx, modulus_length));

    // Set public exponent as Uint8Array
    JSValue exp_array = JS_NewArrayBufferCopy(ctx, (uint8_t*)&public_exponent, 4);
    JS_SetPropertyStr(ctx, public_alg_obj, "publicExponent", exp_array);

    JSValue hash_obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, hash_obj, "name", JS_NewString(ctx, jsrt_crypto_rsa_hash_algorithm_to_string(hash_alg)));
    JS_SetPropertyStr(ctx, public_alg_obj, "hash", hash_obj);

    JS_SetPropertyStr(ctx, public_key_obj, "algorithm", public_alg_obj);

    // Store the raw key data
    JSValue public_key_buffer = JS_NewArrayBufferCopy(ctx, public_key_data, public_key_size);
    JS_SetPropertyStr(ctx, public_key_obj, "__keyData", public_key_buffer);

    // Create private key object
    JSValue private_key_obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, private_key_obj, "type", JS_NewString(ctx, "private"));
    JS_SetPropertyStr(ctx, private_key_obj, "extractable", JS_NewBool(ctx, extractable));
    JS_SetPropertyStr(ctx, private_key_obj, "usages", JS_DupValue(ctx, argv[2]));

    // Set algorithm info for private key (same as public key)
    JS_SetPropertyStr(ctx, private_key_obj, "algorithm", JS_DupValue(ctx, public_alg_obj));

    // Store the raw key data
    JSValue private_key_buffer = JS_NewArrayBufferCopy(ctx, private_key_data, private_key_size);
    JS_SetPropertyStr(ctx, private_key_obj, "__keyData", private_key_buffer);

    // Set the key pair
    JS_SetPropertyStr(ctx, keypair_obj, "publicKey", public_key_obj);
    JS_SetPropertyStr(ctx, keypair_obj, "privateKey", private_key_obj);

    // Cleanup
    jsrt_crypto_rsa_keypair_free(keypair);
    free(public_key_data);
    free(private_key_data);

    return create_resolved_promise(ctx, keypair_obj);
  }

  // EC key generation (ECDSA/ECDH)
  if (alg == JSRT_CRYPTO_ALG_ECDSA || alg == JSRT_CRYPTO_ALG_ECDH) {
    // Get named curve from algorithm object
    JSValue curve_val = JS_GetPropertyStr(ctx, argv[0], "namedCurve");
    const char* curve_name = JS_ToCString(ctx, curve_val);
    JS_FreeValue(ctx, curve_val);

    if (!curve_name) {
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "namedCurve is required for EC algorithms");
      return create_rejected_promise(ctx, error);
    }

    // Parse curve
    jsrt_ec_curve_t curve;
    if (!jsrt_ec_curve_from_string(curve_name, &curve)) {
      JS_FreeCString(ctx, curve_name);
      JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Unsupported EC curve");
      return create_rejected_promise(ctx, error);
    }

    // Get hash algorithm for ECDSA (optional for ECDH)
    const char* hash_name = NULL;
    if (alg == JSRT_CRYPTO_ALG_ECDSA) {
      JSValue hash_val = JS_GetPropertyStr(ctx, argv[0], "hash");
      if (!JS_IsUndefined(hash_val)) {
        if (JS_IsString(hash_val)) {
          hash_name = JS_ToCString(ctx, hash_val);
        } else {
          JSValue hash_name_val = JS_GetPropertyStr(ctx, hash_val, "name");
          hash_name = JS_ToCString(ctx, hash_name_val);
          JS_FreeValue(ctx, hash_name_val);
        }
      }
      JS_FreeValue(ctx, hash_val);
    }

    // Prepare parameters
    jsrt_ec_keygen_params_t params = {
        .algorithm = (alg == JSRT_CRYPTO_ALG_ECDSA) ? JSRT_ECDSA : JSRT_ECDH, .curve = curve, .hash = hash_name};

    // Generate EC key pair
    JSValue result = jsrt_ec_generate_key(ctx, &params);

    // Cleanup
    JS_FreeCString(ctx, curve_name);
    if (hash_name)
      JS_FreeCString(ctx, hash_name);

    if (JS_IsException(result)) {
      return create_rejected_promise(ctx, result);
    }

    return create_resolved_promise(ctx, result);
  }

  JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Algorithm not supported for key generation");
  return create_rejected_promise(ctx, error);
}

JSValue jsrt_subtle_importKey(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 5) {
    JSValue error = jsrt_crypto_throw_error(ctx, "TypeError", "importKey requires 5 arguments");
    return create_rejected_promise(ctx, error);
  }

  // Get format (first argument)
  const char* format = JS_ToCString(ctx, argv[0]);
  if (!format) {
    JSValue error = jsrt_crypto_throw_error(ctx, "TypeError", "Invalid format parameter");
    return create_rejected_promise(ctx, error);
  }

  // Support multiple key formats
  bool is_raw = (strcmp(format, "raw") == 0);
  bool is_spki = (strcmp(format, "spki") == 0);
  bool is_pkcs8 = (strcmp(format, "pkcs8") == 0);
  bool is_pkcs1 = (strcmp(format, "pkcs1") == 0);
  bool is_jwk = (strcmp(format, "jwk") == 0);

  if (!is_raw && !is_spki && !is_pkcs8 && !is_pkcs1 && !is_jwk) {
    JS_FreeCString(ctx, format);
    JSValue error =
        jsrt_crypto_throw_error(ctx, "NotSupportedError", "Supported formats: 'raw', 'spki', 'pkcs8', 'pkcs1', 'jwk'");
    return create_rejected_promise(ctx, error);
  }
  JS_FreeCString(ctx, format);

  // Get key data (second argument) - accept ArrayBuffer / TypedArray / DataView uniformly
  // For JWK format, keyData is an object, not binary data, so skip extraction
  jsrt_str_t key_data = {NULL, 0};
  if (!is_jwk) {
    if (JS_IsException(jsrt_typed_array_data(ctx, argv[1], &key_data))) {
      JSValue error = jsrt_crypto_throw_error(ctx, "DataError", "Invalid key data");
      return create_rejected_promise(ctx, error);
    }
  }

  // Get algorithm (third argument)
  jsrt_crypto_algorithm_t alg = jsrt_crypto_parse_algorithm(ctx, argv[2]);
  if (alg == JSRT_CRYPTO_ALG_UNKNOWN) {
    JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Unsupported algorithm");
    return create_rejected_promise(ctx, error);
  }

  // Get extractable (fourth argument)
  bool extractable = JS_ToBool(ctx, argv[3]);

  // Get usages (fifth argument)
  // For now, just store the usages array as-is

  // Handle different key formats
  JSValue crypto_key = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, crypto_key, "extractable", JS_NewBool(ctx, extractable));
  JS_SetPropertyStr(ctx, crypto_key, "usages", JS_DupValue(ctx, argv[4]));
  JS_SetPropertyStr(ctx, crypto_key, "algorithm", JS_DupValue(ctx, argv[2]));

  if (is_raw) {
    // Handle raw format (existing logic)
    uint8_t* key_data_copy = malloc(key_data.length);
    if (!key_data_copy) {
      JS_FreeValue(ctx, crypto_key);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to allocate key data");
      return create_rejected_promise(ctx, error);
    }
    memcpy(key_data_copy, key_data.start, key_data.length);

    JS_SetPropertyStr(ctx, crypto_key, "type", JS_NewString(ctx, "secret"));
    JSValue key_buffer = JS_NewArrayBuffer(ctx, key_data_copy, key_data.length, NULL, NULL, 0);
    JS_SetPropertyStr(ctx, crypto_key, "__keyData", key_buffer);

    return create_resolved_promise(ctx, crypto_key);
  } else if (is_spki) {
    // Handle SPKI format (SubjectPublicKeyInfo for public keys)
    return jsrt_import_spki_key(ctx, (uint8_t*)key_data.start, key_data.length, alg, crypto_key);
  } else if (is_pkcs8) {
    // Handle PKCS8 format (PKCS#8 for private keys)
    return jsrt_import_pkcs8_key(ctx, (uint8_t*)key_data.start, key_data.length, alg, crypto_key);
  } else if (is_pkcs1) {
    // Handle PKCS1 format (RSAPrivateKey or RSAPublicKey, depending on usages)
    return jsrt_import_pkcs1_key(ctx, (uint8_t*)key_data.start, key_data.length, alg, crypto_key);
  } else if (is_jwk) {
    // Handle JWK format (JSON Web Key) - keyData should be an object
    if (!JS_IsObject(argv[1])) {
      JS_FreeValue(ctx, crypto_key);
      JSValue error = jsrt_crypto_throw_error(ctx, "TypeError", "JWK keyData must be an object");
      return create_rejected_promise(ctx, error);
    }
    return jsrt_import_jwk_key(ctx, argv[1], alg, crypto_key);
  }

  // Should not reach here
  JS_FreeValue(ctx, crypto_key);
  JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Unknown key format");
  return create_rejected_promise(ctx, error);
}

JSValue jsrt_subtle_exportKey(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    JSValue error = jsrt_crypto_throw_error(ctx, "TypeError", "exportKey requires 2 arguments");
    return create_rejected_promise(ctx, error);
  }

  // Get format (first argument)
  const char* format = JS_ToCString(ctx, argv[0]);
  if (!format) {
    JSValue error = jsrt_crypto_throw_error(ctx, "TypeError", "Invalid format parameter");
    return create_rejected_promise(ctx, error);
  }

  // Support basic formats
  bool is_raw = (strcmp(format, "raw") == 0);
  bool is_spki = (strcmp(format, "spki") == 0);
  bool is_pkcs8 = (strcmp(format, "pkcs8") == 0);
  bool is_pkcs1 = (strcmp(format, "pkcs1") == 0);

  if (!is_raw && !is_spki && !is_pkcs8 && !is_pkcs1) {
    JS_FreeCString(ctx, format);
    JSValue error =
        jsrt_crypto_throw_error(ctx, "NotSupportedError", "Supported export formats: 'raw', 'spki', 'pkcs8', 'pkcs1'");
    return create_rejected_promise(ctx, error);
  }

  // Get the key object (second argument)
  JSValue key_obj = argv[1];

  // Check if key is extractable
  JSValue extractable_val = JS_GetPropertyStr(ctx, key_obj, "extractable");
  bool extractable = JS_ToBool(ctx, extractable_val);
  JS_FreeValue(ctx, extractable_val);

  if (!extractable) {
    JS_FreeCString(ctx, format);
    JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Key is not extractable");
    return create_rejected_promise(ctx, error);
  }

  // Get key data
  JSValue key_data_val = JS_GetPropertyStr(ctx, key_obj, "__keyData");
  if (JS_IsUndefined(key_data_val)) {
    JS_FreeCString(ctx, format);
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Key data not found");
    return create_rejected_promise(ctx, error);
  }

  size_t key_data_size;
  uint8_t* key_data = JS_GetArrayBuffer(ctx, &key_data_size, key_data_val);
  if (!key_data) {
    JS_FreeValue(ctx, key_data_val);
    JS_FreeCString(ctx, format);
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Invalid key data");
    return create_rejected_promise(ctx, error);
  }

  // Get key type
  JSValue type_val = JS_GetPropertyStr(ctx, key_obj, "type");
  const char* key_type = JS_ToCString(ctx, type_val);
  JS_FreeValue(ctx, type_val);

  if (is_raw) {
    // For raw format, just return the key data as-is (only for secret keys)
    if (strcmp(key_type, "secret") != 0) {
      JS_FreeCString(ctx, key_type);
      JS_FreeValue(ctx, key_data_val);
      JS_FreeCString(ctx, format);
      JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Raw format only supports secret keys");
      return create_rejected_promise(ctx, error);
    }

    // Create a copy of the key data
    uint8_t* exported_data = malloc(key_data_size);
    if (!exported_data) {
      JS_FreeCString(ctx, key_type);
      JS_FreeValue(ctx, key_data_val);
      JS_FreeCString(ctx, format);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Memory allocation failed");
      return create_rejected_promise(ctx, error);
    }
    memcpy(exported_data, key_data, key_data_size);

    JS_FreeCString(ctx, key_type);
    JS_FreeValue(ctx, key_data_val);
    JS_FreeCString(ctx, format);

    JSValue result = JS_NewArrayBuffer(ctx, exported_data, key_data_size, NULL, NULL, 0);
    return create_resolved_promise(ctx, result);
  } else if (is_spki &&
             (strcmp(key_type, "public") == 0 || strcmp(key_type, "private") == 0)) {
    // Export SPKI. Node.js also allows exporting a private key as SPKI
    // (the public half is derived; export({type:"spki"}) and
    // createPublicKey(privateKey) share this path).
    JSValue result = jsrt_export_spki_key(ctx, key_data, key_data_size);
    JS_FreeCString(ctx, key_type);
    JS_FreeValue(ctx, key_data_val);
    JS_FreeCString(ctx, format);
    return result;
  } else if (is_pkcs8 && strcmp(key_type, "private") == 0) {
    // Export private key in PKCS8 format
    JSValue result = jsrt_export_pkcs8_key(ctx, key_data, key_data_size);
    JS_FreeCString(ctx, key_type);
    JS_FreeValue(ctx, key_data_val);
    JS_FreeCString(ctx, format);
    return result;
  } else if (is_pkcs1 && (strcmp(key_type, "private") == 0 || strcmp(key_type, "public") == 0)) {
    // Export RSA key in PKCS1 format (RSAPrivateKey / RSAPublicKey)
    bool is_public = (strcmp(key_type, "public") == 0);
    JSValue result = jsrt_export_pkcs1_key(ctx, key_data, key_data_size, is_public);
    JS_FreeCString(ctx, key_type);
    JS_FreeValue(ctx, key_data_val);
    JS_FreeCString(ctx, format);
    return result;
  } else {
    // Format/key type mismatch
    JS_FreeCString(ctx, key_type);
    JS_FreeValue(ctx, key_data_val);
    JS_FreeCString(ctx, format);
    JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Format does not match key type");
    return create_rejected_promise(ctx, error);
  }
}

JSValue jsrt_subtle_deriveKey(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 5) {
    JSValue error = jsrt_crypto_throw_error(ctx, "TypeError", "deriveKey requires 5 arguments");
    return create_rejected_promise(ctx, error);
  }

  // Parse algorithm (first argument)
  jsrt_crypto_algorithm_t alg = jsrt_crypto_parse_algorithm(ctx, argv[0]);
  if (alg == JSRT_CRYPTO_ALG_UNKNOWN) {
    JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Unsupported algorithm");
    return create_rejected_promise(ctx, error);
  }

  // PBKDF2 implementation
  if (alg == JSRT_CRYPTO_ALG_PBKDF2) {
    // Get base key (second argument)
    JSValue base_key_data_val = JS_GetPropertyStr(ctx, argv[1], "__keyData");
    if (JS_IsUndefined(base_key_data_val)) {
      JS_FreeValue(ctx, base_key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Invalid base key object");
      return create_rejected_promise(ctx, error);
    }

    jsrt_str_t base_key_data;
    if (JS_IsException(jsrt_typed_array_data(ctx, base_key_data_val, &base_key_data))) {
      JS_FreeValue(ctx, base_key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Invalid base key data");
      return create_rejected_promise(ctx, error);
    }

    // Get salt from algorithm parameters
    JSValue salt_val = JS_GetPropertyStr(ctx, argv[0], "salt");
    if (JS_IsUndefined(salt_val)) {
      JS_FreeValue(ctx, salt_val);
      JS_FreeValue(ctx, base_key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "PBKDF2 requires salt parameter");
      return create_rejected_promise(ctx, error);
    }

    // Get salt data - accept ArrayBuffer / TypedArray / DataView uniformly
    jsrt_str_t salt;
    if (JS_IsException(jsrt_typed_array_data(ctx, salt_val, &salt))) {
      JS_FreeValue(ctx, salt_val);
      JS_FreeValue(ctx, base_key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Invalid salt parameter");
      return create_rejected_promise(ctx, error);
    }

    // Get iterations from algorithm parameters
    JSValue iterations_val = JS_GetPropertyStr(ctx, argv[0], "iterations");
    uint32_t iterations = 1000;  // Default
    if (!JS_IsUndefined(iterations_val)) {
      JS_ToUint32(ctx, &iterations, iterations_val);
    }
    JS_FreeValue(ctx, iterations_val);

    // Get hash algorithm from algorithm parameters
    JSValue hash_val = JS_GetPropertyStr(ctx, argv[0], "hash");
    jsrt_crypto_algorithm_t hash_alg = JSRT_CRYPTO_ALG_SHA256;  // Default
    if (!JS_IsUndefined(hash_val)) {
      hash_alg = jsrt_crypto_parse_algorithm(ctx, hash_val);
    }
    JS_FreeValue(ctx, hash_val);

    // Get derived key algorithm (third argument)
    jsrt_crypto_algorithm_t derived_alg = jsrt_crypto_parse_algorithm(ctx, argv[2]);
    if (derived_alg == JSRT_CRYPTO_ALG_UNKNOWN) {
      JS_FreeValue(ctx, salt_val);
      JS_FreeValue(ctx, base_key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Unsupported derived key algorithm");
      return create_rejected_promise(ctx, error);
    }

    // Get key length from derived algorithm
    JSValue derived_length_val = JS_GetPropertyStr(ctx, argv[2], "length");
    uint32_t key_length_bits = 256;  // Default
    if (!JS_IsUndefined(derived_length_val)) {
      JS_ToUint32(ctx, &key_length_bits, derived_length_val);
    }
    JS_FreeValue(ctx, derived_length_val);

    size_t key_length_bytes = key_length_bits / 8;

    // Set up PBKDF2 parameters
    jsrt_pbkdf2_params_t pbkdf2_params = {0};
    pbkdf2_params.hash_algorithm = hash_alg;
    pbkdf2_params.salt = (uint8_t*)salt.start;
    pbkdf2_params.salt_length = salt.length;
    pbkdf2_params.iterations = iterations;

    // Derive the key
    uint8_t* derived_key_data;
    int result = jsrt_crypto_pbkdf2_derive_key(&pbkdf2_params, base_key_data.start, base_key_data.length,
                                               key_length_bytes, &derived_key_data);

    // Clean up
    JS_FreeValue(ctx, salt_val);
    JS_FreeValue(ctx, base_key_data_val);

    if (result != 0) {
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Key derivation failed");
      return create_rejected_promise(ctx, error);
    }

    // Get extractable flag (fourth argument)
    bool extractable = JS_ToBool(ctx, argv[3]);

    // Create CryptoKey object
    JSValue crypto_key = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, crypto_key, "type", JS_NewString(ctx, "secret"));
    JS_SetPropertyStr(ctx, crypto_key, "extractable", JS_NewBool(ctx, extractable));

    // Set usages (fifth argument)
    JS_SetPropertyStr(ctx, crypto_key, "usages", JS_DupValue(ctx, argv[4]));

    // Set algorithm
    JS_SetPropertyStr(ctx, crypto_key, "algorithm", JS_DupValue(ctx, argv[2]));

    // Store the derived key data as ArrayBuffer
    JSValue key_buffer = JS_NewArrayBuffer(ctx, derived_key_data, key_length_bytes, NULL, NULL, 0);
    JS_SetPropertyStr(ctx, crypto_key, "__keyData", key_buffer);

    return create_resolved_promise(ctx, crypto_key);
  }

  JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Algorithm not supported for key derivation");
  return create_rejected_promise(ctx, error);
}

// Helper function for HKDF deriveBits
static JSValue jsrt_subtle_derive_hkdf_bits(JSContext* ctx, JSValueConst algorithm, JSValueConst base_key,
                                            JSValueConst length_arg) {
  // Get key material from CryptoKey object
  JSValue key_data_val = JS_GetPropertyStr(ctx, base_key, "__keyData");
  if (JS_IsUndefined(key_data_val)) {
    JS_FreeValue(ctx, key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Invalid CryptoKey object");
    return create_rejected_promise(ctx, error);
  }

  jsrt_str_t key_data;
  if (JS_IsException(jsrt_typed_array_data(ctx, key_data_val, &key_data))) {
    JS_FreeValue(ctx, key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Invalid key data");
    return create_rejected_promise(ctx, error);
  }

  // Get length parameter (in bits)
  uint32_t length_bits = 256;  // Default
  if (!JS_IsUndefined(length_arg)) {
    if (JS_ToUint32(ctx, &length_bits, length_arg) < 0) {
      JS_FreeValue(ctx, key_data_val);
      JSValue error = jsrt_crypto_throw_error(ctx, "TypeError", "Invalid length parameter");
      return create_rejected_promise(ctx, error);
    }
  }

  size_t length_bytes = (length_bits + 7) / 8;

  // Parse HKDF parameters from algorithm object
  jsrt_hkdf_params_t hkdf_params = {0};

  // Get hash algorithm
  JSValue hash_val = JS_GetPropertyStr(ctx, algorithm, "hash");
  if (JS_IsString(hash_val)) {
    const char* hash_name = JS_ToCString(ctx, hash_val);
    if (hash_name) {
      if (strcmp(hash_name, "SHA-1") == 0) {
        hkdf_params.hash_algorithm = JSRT_CRYPTO_ALG_SHA1;
      } else if (strcmp(hash_name, "SHA-256") == 0) {
        hkdf_params.hash_algorithm = JSRT_CRYPTO_ALG_SHA256;
      } else if (strcmp(hash_name, "SHA-384") == 0) {
        hkdf_params.hash_algorithm = JSRT_CRYPTO_ALG_SHA384;
      } else if (strcmp(hash_name, "SHA-512") == 0) {
        hkdf_params.hash_algorithm = JSRT_CRYPTO_ALG_SHA512;
      } else {
        hkdf_params.hash_algorithm = JSRT_CRYPTO_ALG_SHA256;  // Default
      }
      JS_FreeCString(ctx, hash_name);
    }
  } else {
    hkdf_params.hash_algorithm = JSRT_CRYPTO_ALG_SHA256;  // Default
  }
  JS_FreeValue(ctx, hash_val);

  // Get salt parameter (optional) - accept ArrayBuffer / TypedArray / DataView
  JSValue salt_val = JS_GetPropertyStr(ctx, algorithm, "salt");
  if (JS_IsObject(salt_val)) {
    jsrt_str_t salt;
    if (!JS_IsException(jsrt_typed_array_data(ctx, salt_val, &salt)) && salt.length > 0) {
      hkdf_params.salt = malloc(salt.length);
      if (hkdf_params.salt) {
        memcpy(hkdf_params.salt, salt.start, salt.length);
        hkdf_params.salt_length = salt.length;
      }
    }
  }
  JS_FreeValue(ctx, salt_val);

  // Get info parameter (optional) - accept ArrayBuffer / TypedArray / DataView
  JSValue info_val = JS_GetPropertyStr(ctx, algorithm, "info");
  if (JS_IsObject(info_val)) {
    jsrt_str_t info;
    if (!JS_IsException(jsrt_typed_array_data(ctx, info_val, &info)) && info.length > 0) {
      hkdf_params.info = malloc(info.length);
      if (hkdf_params.info) {
        memcpy(hkdf_params.info, info.start, info.length);
        hkdf_params.info_length = info.length;
      }
    }
  }
  JS_FreeValue(ctx, info_val);

  // Perform HKDF
  uint8_t* derived_key = NULL;
  int result = jsrt_crypto_hkdf_derive_key(&hkdf_params, key_data.start, key_data.length, length_bytes, &derived_key);

  // Cleanup
  JS_FreeValue(ctx, key_data_val);
  free(hkdf_params.salt);
  free(hkdf_params.info);

  if (result != 0 || !derived_key) {
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "HKDF derivation failed");
    return create_rejected_promise(ctx, error);
  }

  // Create ArrayBuffer for result
  JSValue result_buffer = JS_NewArrayBufferCopy(ctx, derived_key, length_bytes);
  free(derived_key);

  return create_resolved_promise(ctx, result_buffer);
}

// Helper function for PBKDF2 deriveBits
static JSValue jsrt_subtle_derive_pbkdf2_bits(JSContext* ctx, JSValueConst algorithm, JSValueConst base_key,
                                              JSValueConst length_arg) {
  // Get base key data from CryptoKey object
  JSValue key_data_val = JS_GetPropertyStr(ctx, base_key, "__keyData");
  if (JS_IsUndefined(key_data_val)) {
    JS_FreeValue(ctx, key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Invalid base key object");
    return create_rejected_promise(ctx, error);
  }

  jsrt_str_t key_data;
  if (JS_IsException(jsrt_typed_array_data(ctx, key_data_val, &key_data))) {
    JS_FreeValue(ctx, key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Invalid base key data");
    return create_rejected_promise(ctx, error);
  }

  // Get length (in bits) from length_arg
  uint32_t length_bits = 0;
  if (JS_IsNumber(length_arg)) {
    JS_ToUint32(ctx, &length_bits, length_arg);
  }
  if (length_bits == 0) {
    JS_FreeValue(ctx, key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "PBKDF2 requires non-zero length");
    return create_rejected_promise(ctx, error);
  }
  size_t length_bytes = length_bits / 8;

  // Get salt from algorithm parameters
  JSValue salt_val = JS_GetPropertyStr(ctx, algorithm, "salt");
  if (JS_IsUndefined(salt_val)) {
    JS_FreeValue(ctx, salt_val);
    JS_FreeValue(ctx, key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "PBKDF2 requires salt parameter");
    return create_rejected_promise(ctx, error);
  }

  // Get salt data - accept ArrayBuffer / TypedArray / DataView uniformly
  jsrt_str_t salt;
  if (JS_IsException(jsrt_typed_array_data(ctx, salt_val, &salt))) {
    JS_FreeValue(ctx, salt_val);
    JS_FreeValue(ctx, key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Invalid salt parameter");
    return create_rejected_promise(ctx, error);
  }

  // Get iterations from algorithm parameters
  JSValue iterations_val = JS_GetPropertyStr(ctx, algorithm, "iterations");
  uint32_t iterations = 1000;  // Default
  if (!JS_IsUndefined(iterations_val)) {
    JS_ToUint32(ctx, &iterations, iterations_val);
  }
  JS_FreeValue(ctx, iterations_val);

  // Get hash algorithm from algorithm parameters
  JSValue hash_val = JS_GetPropertyStr(ctx, algorithm, "hash");
  jsrt_crypto_algorithm_t hash_alg = JSRT_CRYPTO_ALG_SHA256;  // Default
  if (!JS_IsUndefined(hash_val)) {
    hash_alg = jsrt_crypto_parse_algorithm(ctx, hash_val);
  }
  JS_FreeValue(ctx, hash_val);

  // Set up PBKDF2 parameters
  jsrt_pbkdf2_params_t pbkdf2_params = {0};
  pbkdf2_params.hash_algorithm = hash_alg;
  pbkdf2_params.salt = (uint8_t*)salt.start;
  pbkdf2_params.salt_length = salt.length;
  pbkdf2_params.iterations = iterations;

  // Perform PBKDF2 key derivation
  uint8_t* derived_key = NULL;
  int result = jsrt_crypto_pbkdf2_derive_key(&pbkdf2_params, key_data.start, key_data.length, length_bytes, &derived_key);

  // Cleanup
  JS_FreeValue(ctx, salt_val);
  JS_FreeValue(ctx, key_data_val);

  if (result != 0 || !derived_key) {
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "PBKDF2 key derivation failed");
    return create_rejected_promise(ctx, error);
  }

  // Create ArrayBuffer for result
  JSValue result_buffer = JS_NewArrayBufferCopy(ctx, derived_key, length_bytes);
  free(derived_key);

  return create_resolved_promise(ctx, result_buffer);
}

JSValue jsrt_subtle_deriveBits(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 3) {
    JSValue error = jsrt_crypto_throw_error(ctx, "TypeError", "deriveBits requires 3 arguments");
    return create_rejected_promise(ctx, error);
  }

  // Parse algorithm (first argument)
  jsrt_crypto_algorithm_t alg = jsrt_crypto_parse_algorithm(ctx, argv[0]);
  if (alg == JSRT_CRYPTO_ALG_UNKNOWN) {
    JSValue error = jsrt_crypto_throw_error(ctx, "NotSupportedError", "Unsupported algorithm");
    return create_rejected_promise(ctx, error);
  }

  // Check if algorithm supports key derivation
  if (alg != JSRT_CRYPTO_ALG_ECDH && alg != JSRT_CRYPTO_ALG_HKDF && alg != JSRT_CRYPTO_ALG_PBKDF2) {
    JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Algorithm not suitable for key derivation");
    return create_rejected_promise(ctx, error);
  }

  // Handle different key derivation algorithms
  if (alg == JSRT_CRYPTO_ALG_HKDF) {
    // HKDF derivation
    return jsrt_subtle_derive_hkdf_bits(ctx, argv[0], argv[1], argv[2]);
  } else if (alg == JSRT_CRYPTO_ALG_PBKDF2) {
    // PBKDF2 derivation
    return jsrt_subtle_derive_pbkdf2_bits(ctx, argv[0], argv[1], argv[2]);
  }

  // ECDH derivation (original implementation continues below)
  // Get private key data from CryptoKey object (second argument)
  JSValue priv_key_data_val = JS_GetPropertyStr(ctx, argv[1], "__keyData");
  if (JS_IsUndefined(priv_key_data_val)) {
    JS_FreeValue(ctx, priv_key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Invalid private CryptoKey object");
    return create_rejected_promise(ctx, error);
  }

  size_t priv_key_data_size;
  uint8_t* priv_key_data = JS_GetArrayBuffer(ctx, &priv_key_data_size, priv_key_data_val);
  if (!priv_key_data) {
    JS_FreeValue(ctx, priv_key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Invalid private key data");
    return create_rejected_promise(ctx, error);
  }

  // Get public key from algorithm parameter
  JSValue pub_key_val = JS_GetPropertyStr(ctx, argv[0], "public");
  if (JS_IsUndefined(pub_key_val)) {
    JS_FreeValue(ctx, priv_key_data_val);
    JS_FreeValue(ctx, pub_key_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "TypeError", "ECDH requires public key parameter");
    return create_rejected_promise(ctx, error);
  }

  // Get public key data
  JSValue pub_key_data_val = JS_GetPropertyStr(ctx, pub_key_val, "__keyData");
  if (JS_IsUndefined(pub_key_data_val)) {
    JS_FreeValue(ctx, priv_key_data_val);
    JS_FreeValue(ctx, pub_key_val);
    JS_FreeValue(ctx, pub_key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Invalid public CryptoKey object");
    return create_rejected_promise(ctx, error);
  }

  size_t pub_key_data_size;
  uint8_t* pub_key_data = JS_GetArrayBuffer(ctx, &pub_key_data_size, pub_key_data_val);
  if (!pub_key_data) {
    JS_FreeValue(ctx, priv_key_data_val);
    JS_FreeValue(ctx, pub_key_val);
    JS_FreeValue(ctx, pub_key_data_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "InvalidAccessError", "Invalid public key data");
    return create_rejected_promise(ctx, error);
  }

  // Get length parameter (third argument) - number of bits to derive
  uint32_t length_bits = 256;  // Default
  if (!JS_IsUndefined(argv[2])) {
    JS_ToUint32(ctx, &length_bits, argv[2]);
  }

  // Convert bits to bytes (round up)
  size_t length_bytes = (length_bits + 7) / 8;

  // Create EC keys from DER-encoded key data
  const unsigned char* priv_key_ptr = priv_key_data;
  const unsigned char* pub_key_ptr = pub_key_data;
  void* ec_private_key = NULL;
  void* ec_public_key = NULL;

  void* (*d2i_AutoPrivateKey)(void** a, const unsigned char** pp, long length) =
      JSRT_DLSYM(openssl_handle, "d2i_AutoPrivateKey");
  void* (*d2i_PUBKEY)(void** a, const unsigned char** pp, long length) = JSRT_DLSYM(openssl_handle, "d2i_PUBKEY");

  if (d2i_AutoPrivateKey) {
    ec_private_key = d2i_AutoPrivateKey(NULL, &priv_key_ptr, priv_key_data_size);
  }
  if (d2i_PUBKEY) {
    ec_public_key = d2i_PUBKEY(NULL, &pub_key_ptr, pub_key_data_size);
  }

  JS_FreeValue(ctx, priv_key_data_val);
  JS_FreeValue(ctx, pub_key_val);
  JS_FreeValue(ctx, pub_key_data_val);

  if (!ec_private_key || !ec_public_key) {
    if (ec_private_key) {
      jsrt_evp_pkey_free_wrapper(ec_private_key);
    }
    if (ec_public_key) {
      jsrt_evp_pkey_free_wrapper(ec_public_key);
    }
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to create EC keys");
    return create_rejected_promise(ctx, error);
  }

  // Setup ECDH parameters
  jsrt_ecdh_derive_params_t ecdh_params;
  ecdh_params.public_key = ec_public_key;
  ecdh_params.public_key_len = pub_key_data_size;

  // Perform ECDH key derivation
  JSValue derived_bits = jsrt_ec_derive_bits(ctx, ec_private_key, &ecdh_params);

  // Free the EC keys
  if (ec_private_key) {
    jsrt_evp_pkey_free_wrapper(ec_private_key);
  }
  if (ec_public_key) {
    jsrt_evp_pkey_free_wrapper(ec_public_key);
  }

  if (JS_IsException(derived_bits)) {
    return create_rejected_promise(ctx, derived_bits);
  }

  // If the requested length is different from what we got, truncate or error
  size_t derived_size;
  uint8_t* derived_data = JS_GetArrayBuffer(ctx, &derived_size, derived_bits);
  if (derived_data && length_bytes < derived_size) {
    // Truncate to requested length
    JSValue truncated = JS_NewArrayBufferCopy(ctx, derived_data, length_bytes);
    JS_FreeValue(ctx, derived_bits);
    return create_resolved_promise(ctx, truncated);
  }

  return create_resolved_promise(ctx, derived_bits);
}

// SPKI (SubjectPublicKeyInfo) key import function
JSValue jsrt_import_spki_key(JSContext* ctx, const uint8_t* key_data, size_t key_data_size, jsrt_crypto_algorithm_t alg,
                             JSValue crypto_key) {
  // Get OpenSSL handle
#ifdef _WIN32
  // openssl_handle provided by crypto.h
#else
  // openssl_handle provided by crypto.h
#endif

  // Load OpenSSL functions
  void* (*d2i_PUBKEY)(void** a, const unsigned char** pp, long length) = JSRT_DLSYM(openssl_handle, "d2i_PUBKEY");
  void (*EVP_PKEY_free)(void* pkey) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
  int (*i2d_PUBKEY)(void* a, unsigned char** pp) = JSRT_DLSYM(openssl_handle, "i2d_PUBKEY");

  if (!d2i_PUBKEY || !EVP_PKEY_free || !i2d_PUBKEY) {
    JS_FreeValue(ctx, crypto_key);
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Required OpenSSL functions not available");
    return create_rejected_promise(ctx, error);
  }

  // Parse SPKI data to create EVP_PKEY
  const unsigned char* key_ptr = key_data;
  void* pkey = d2i_PUBKEY(NULL, &key_ptr, key_data_size);
  if (!pkey) {
    JS_FreeValue(ctx, crypto_key);
    JSValue error = jsrt_crypto_throw_error(ctx, "DataError", "Invalid SPKI key data");
    return create_rejected_promise(ctx, error);
  }

  // Convert back to DER to store in key object
  unsigned char* der_data = NULL;
  int der_len = i2d_PUBKEY(pkey, &der_data);
  if (der_len <= 0 || !der_data) {
    EVP_PKEY_free(pkey);
    JS_FreeValue(ctx, crypto_key);
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to serialize public key");
    return create_rejected_promise(ctx, error);
  }

  // Create a copy of the DER data for the key object
  uint8_t* der_copy = malloc(der_len);
  if (!der_copy) {
    EVP_PKEY_free(pkey);
    void (*OPENSSL_free)(void*) = JSRT_DLSYM(openssl_handle, "OPENSSL_free");
    if (OPENSSL_free)
      OPENSSL_free(der_data);
    JS_FreeValue(ctx, crypto_key);
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Memory allocation failed");
    return create_rejected_promise(ctx, error);
  }
  memcpy(der_copy, der_data, der_len);

  // Clean up OpenSSL resources
  EVP_PKEY_free(pkey);
  void (*OPENSSL_free)(void*) = JSRT_DLSYM(openssl_handle, "OPENSSL_free");
  if (OPENSSL_free)
    OPENSSL_free(der_data);

  // Set key properties
  JS_SetPropertyStr(ctx, crypto_key, "type", JS_NewString(ctx, "public"));
  int modulus_bits = jsrt_rsa_der_bits(der_copy, (size_t)der_len);
  JSValue key_buffer = JS_NewArrayBufferCopy(ctx, der_copy, der_len);
  free(der_copy);
  JS_SetPropertyStr(ctx, crypto_key, "__keyData", key_buffer);
  if (modulus_bits > 0) JS_SetPropertyStr(ctx, crypto_key, "modulusLength", JS_NewInt32(ctx, modulus_bits));

  JSRT_Debug("JSRT_Crypto: Successfully imported SPKI public key (%d bytes)", der_len);
  return create_resolved_promise(ctx, crypto_key);
}

// Extract the RSA modulus bit length from a DER-encoded key (PKCS#8, PKCS#1 or SPKI).
// Returns 0 when the data cannot be parsed.
int jsrt_rsa_der_bits(const uint8_t* key_data, size_t key_data_size) {
  int (*EVP_PKEY_bits)(const void*) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_bits");
  int (*EVP_PKEY_id)(const void*) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_id");
  void* (*EVP_PKEY_free)(void*) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
  void* (*d2i_PKCS8_PRIV_KEY_INFO)(void**, const unsigned char**, long) =
      JSRT_DLSYM(openssl_handle, "d2i_PKCS8_PRIV_KEY_INFO");
  void* (*EVP_PKCS82PKEY)(void*) = JSRT_DLSYM(openssl_handle, "EVP_PKCS82PKEY");
  void (*PKCS8_PRIV_KEY_INFO_free)(void*) = JSRT_DLSYM(openssl_handle, "PKCS8_PRIV_KEY_INFO_free");
  void* (*d2i_PrivateKey)(int, void**, const unsigned char**, long) =
      JSRT_DLSYM(openssl_handle, "d2i_PrivateKey");
  void* (*d2i_PUBKEY)(void**, const unsigned char**, long) = JSRT_DLSYM(openssl_handle, "d2i_PUBKEY");
  if (!EVP_PKEY_bits || !EVP_PKEY_free || !EVP_PKEY_id) return 0;

  void* pkey = NULL;
  const unsigned char* p = key_data;
  // PKCS#8 private key
  if (d2i_PKCS8_PRIV_KEY_INFO && EVP_PKCS82PKEY && PKCS8_PRIV_KEY_INFO_free) {
    const unsigned char* q = key_data;
    void* p8 = d2i_PKCS8_PRIV_KEY_INFO(NULL, &q, (long)key_data_size);
    if (p8) {
      pkey = EVP_PKCS82PKEY(p8);
      PKCS8_PRIV_KEY_INFO_free(p8);
    }
  }
  // PKCS#1 private key (RSAPrivateKey)
  if (!pkey && d2i_PrivateKey) {
    p = key_data;
    pkey = d2i_PrivateKey(6 /* EVP_PKEY_RSA */, NULL, &p, (long)key_data_size);
  }
  // SPKI public key
  if (!pkey && d2i_PUBKEY) {
    p = key_data;
    pkey = d2i_PUBKEY(NULL, &p, (long)key_data_size);
  }
  if (!pkey) return 0;
  int bits = EVP_PKEY_bits(pkey);
  EVP_PKEY_free(pkey);
  return bits > 0 ? bits : 0;
}

// PKCS#1 key import: try RSAPrivateKey first, then RSAPublicKey. PKCS#1 DER
// carries no type tag, so the Node.js `type: 'pkcs1'` hint is ambiguous.
JSValue jsrt_import_pkcs1_key(JSContext* ctx, const uint8_t* key_data, size_t key_data_size,
                              jsrt_crypto_algorithm_t alg, JSValue crypto_key) {
  void* (*d2i_PrivateKey)(int type, void** a, const unsigned char** pp, long length) =
      JSRT_DLSYM(openssl_handle, "d2i_PrivateKey");
  void (*EVP_PKEY_free)(void* pkey) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
  int (*i2d_PrivateKey)(void* a, unsigned char** pp) = JSRT_DLSYM(openssl_handle, "i2d_PrivateKey");

  if (!d2i_PrivateKey || !EVP_PKEY_free || !i2d_PrivateKey) {
    JS_FreeValue(ctx, crypto_key);
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Required OpenSSL functions not available");
    return create_rejected_promise(ctx, error);
  }

  // `type: "pkcs1"` is only a hint: field keys are frequently mislabeled, and
  // BoringSSL's d2i_PrivateKey(EVP_PKEY_RSA) rejects PrivateKeyInfo input
  // (EVP_PKEY_id != EVP_PKEY_RSA => EVP_R_DIFFERENT_KEY_TYPES). Probe the
  // encoding explicitly like Node.js' decoder does.
  const unsigned char* key_ptr = key_data;
  void* pkey = d2i_PrivateKey(6 /* EVP_PKEY_RSA */, NULL, &key_ptr,
                              (long)key_data_size);
  if (!pkey) {
    ERR_clear_error();
    key_ptr = key_data;
    void* (*d2i_AutoPrivateKey)(void** a, const unsigned char** pp, long length) =
        JSRT_DLSYM(openssl_handle, "d2i_AutoPrivateKey");
    if (d2i_AutoPrivateKey) {
      pkey = d2i_AutoPrivateKey(NULL, &key_ptr, (long)key_data_size);
    }
  }
  if (!pkey) {
    // Not an RSAPrivateKey: fall back to the RSAPublicKey form.
    ERR_clear_error();
    JSValue pub = jsrt_import_pkcs1_public_key(ctx, key_data, key_data_size, alg, crypto_key);
    return pub;
  }

  unsigned char* der_data = NULL;
  int der_len = i2d_PrivateKey(pkey, &der_data);
  if (der_len <= 0 || !der_data) {
    EVP_PKEY_free(pkey);
    JS_FreeValue(ctx, crypto_key);
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to serialize private key");
    return create_rejected_promise(ctx, error);
  }

  int bits = jsrt_rsa_der_bits((const uint8_t*)der_data, (size_t)der_len);
  JSValue key_buffer = JS_NewArrayBufferCopy(ctx, der_data, der_len);
  void (*OPENSSL_free)(void*) = JSRT_DLSYM(openssl_handle, "OPENSSL_free");
  if (OPENSSL_free) OPENSSL_free(der_data);
  EVP_PKEY_free(pkey);
  if (JS_IsException(key_buffer)) {
    JS_FreeValue(ctx, crypto_key);
    return create_rejected_promise(ctx, key_buffer);
  }

  JS_SetPropertyStr(ctx, crypto_key, "type", JS_NewString(ctx, "private"));
  JS_SetPropertyStr(ctx, crypto_key, "__keyData", key_buffer);
  if (bits > 0) JS_SetPropertyStr(ctx, crypto_key, "modulusLength", JS_NewInt32(ctx, bits));
  JSRT_Debug("JSRT_Crypto: Successfully imported PKCS1 private key (%d bytes)", der_len);
  return create_resolved_promise(ctx, crypto_key);
}

// PKCS#1 public key import function (RSAPublicKey DER)
JSValue jsrt_import_pkcs1_public_key(JSContext* ctx, const uint8_t* key_data, size_t key_data_size,
                                     jsrt_crypto_algorithm_t alg, JSValue crypto_key) {
  void* (*d2i_PUBKEY)(void** a, const unsigned char** pp, long length) = JSRT_DLSYM(openssl_handle, "d2i_PUBKEY");
  void (*EVP_PKEY_free)(void* pkey) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
  int (*i2d_PUBKEY)(void* a, unsigned char** pp) = JSRT_DLSYM(openssl_handle, "i2d_PUBKEY");
  void* (*EVP_PKEY_new)(void) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_new");
  void* (*d2i_RSAPublicKey)(void** a, const unsigned char** pp, long length) =
      JSRT_DLSYM(openssl_handle, "d2i_RSAPublicKey");
  int (*EVP_PKEY_assign)(void* pkey, int type, void* rsa) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_assign");

  if (!d2i_PUBKEY || !EVP_PKEY_free || !i2d_PUBKEY || !EVP_PKEY_new || !d2i_RSAPublicKey ||
      !EVP_PKEY_assign) {
    JS_FreeValue(ctx, crypto_key);
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Required OpenSSL functions not available");
    return create_rejected_promise(ctx, error);
  }

  const unsigned char* key_ptr = key_data;
  void* rsa = d2i_RSAPublicKey(NULL, &key_ptr, (long)key_data_size);
  if (!rsa) {
    JS_FreeValue(ctx, crypto_key);
    JSValue error = jsrt_crypto_throw_error(ctx, "DataError", "Invalid PKCS1 public key data");
    return create_rejected_promise(ctx, error);
  }
  void* pkey = EVP_PKEY_new();
  if (!pkey || EVP_PKEY_assign(pkey, 6 /* EVP_PKEY_RSA */, rsa) != 1) {
    if (pkey) EVP_PKEY_free(pkey);
    JS_FreeValue(ctx, crypto_key);
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to wrap RSA public key");
    return create_rejected_promise(ctx, error);
  }

  unsigned char* der_data = NULL;
  int der_len = i2d_PUBKEY(pkey, &der_data);
  if (der_len <= 0 || !der_data) {
    EVP_PKEY_free(pkey);
    JS_FreeValue(ctx, crypto_key);
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to serialize public key");
    return create_rejected_promise(ctx, error);
  }
  JSValue key_buffer = JS_NewArrayBufferCopy(ctx, der_data, der_len);
  void (*OPENSSL_free)(void*) = JSRT_DLSYM(openssl_handle, "OPENSSL_free");
  if (OPENSSL_free) OPENSSL_free(der_data);
  EVP_PKEY_free(pkey);
  if (JS_IsException(key_buffer)) {
    JS_FreeValue(ctx, crypto_key);
    return create_rejected_promise(ctx, key_buffer);
  }

  JS_SetPropertyStr(ctx, crypto_key, "type", JS_NewString(ctx, "public"));
  JS_SetPropertyStr(ctx, crypto_key, "__keyData", key_buffer);
  int bits = jsrt_rsa_der_bits((const uint8_t*)der_data, (size_t)der_len);
  if (bits > 0) JS_SetPropertyStr(ctx, crypto_key, "modulusLength", JS_NewInt32(ctx, bits));
  return create_resolved_promise(ctx, crypto_key);
}

// Export an RSA key as PKCS#1 DER (type "pkcs1"): private RSAPrivateKey or
// public RSAPublicKey, depending on the key type.
JSValue jsrt_export_pkcs1_key(JSContext* ctx, const uint8_t* key_data, size_t key_data_size,
                              bool is_public) {
  void* (*d2i_PrivateKey)(int type, void** a, const unsigned char** pp, long length) =
      JSRT_DLSYM(openssl_handle, "d2i_PrivateKey");
  void* (*d2i_PUBKEY)(void** a, const unsigned char** pp, long length) = JSRT_DLSYM(openssl_handle, "d2i_PUBKEY");
  int (*i2d_PrivateKey)(void* a, unsigned char** pp) = JSRT_DLSYM(openssl_handle, "i2d_PrivateKey");
  int (*i2d_RSAPublicKey)(void* a, unsigned char** pp) = JSRT_DLSYM(openssl_handle, "i2d_RSAPublicKey");
  void* (*EVP_PKEY_get1_RSA)(void* pkey) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_get1_RSA");
  void (*RSA_free)(void* rsa) = JSRT_DLSYM(openssl_handle, "RSA_free");
  void (*EVP_PKEY_free)(void* pkey) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");

  if (!EVP_PKEY_free) {
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Required OpenSSL functions not available");
    return create_rejected_promise(ctx, error);
  }

  const unsigned char* p = key_data;
  void* pkey = NULL;
  if (is_public) {
    if (!d2i_PUBKEY) {
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Required OpenSSL functions not available");
      return create_rejected_promise(ctx, error);
    }
    pkey = d2i_PUBKEY(NULL, &p, (long)key_data_size);
  } else {
    if (!d2i_PrivateKey) {
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Required OpenSSL functions not available");
      return create_rejected_promise(ctx, error);
    }
    pkey = d2i_PrivateKey(6 /* EVP_PKEY_RSA */, NULL, &p, (long)key_data_size);
  }
  if (!pkey) {
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to parse private key");
    return create_rejected_promise(ctx, error);
  }

  unsigned char* der_data = NULL;
  int der_len;
  if (is_public) {
    void* rsa = EVP_PKEY_get1_RSA ? EVP_PKEY_get1_RSA(pkey) : NULL;
    if (!rsa || !i2d_RSAPublicKey || !RSA_free) {
      if (rsa && RSA_free) RSA_free(rsa);
      EVP_PKEY_free(pkey);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to convert to PKCS1 format");
      return create_rejected_promise(ctx, error);
    }
    der_len = i2d_RSAPublicKey(rsa, &der_data);
    RSA_free(rsa);
  } else {
    if (!i2d_PrivateKey) {
      EVP_PKEY_free(pkey);
      JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to parse private key");
      return create_rejected_promise(ctx, error);
    }
    der_len = i2d_PrivateKey(pkey, &der_data);
  }
  if (der_len <= 0 || !der_data) {
    EVP_PKEY_free(pkey);
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to convert to PKCS1 format");
    return create_rejected_promise(ctx, error);
  }

  JSValue result = JS_NewArrayBufferCopy(ctx, der_data, der_len);
  void (*OPENSSL_free)(void*) = JSRT_DLSYM(openssl_handle, "OPENSSL_free");
  if (OPENSSL_free) OPENSSL_free(der_data);
  EVP_PKEY_free(pkey);
  if (JS_IsException(result)) return create_rejected_promise(ctx, result);
  return create_resolved_promise(ctx, result);
}

// PKCS8 private key import function
JSValue jsrt_import_pkcs8_key(JSContext* ctx, const uint8_t* key_data, size_t key_data_size,
                              jsrt_crypto_algorithm_t alg, JSValue crypto_key) {
  // Get OpenSSL handle
#ifdef _WIN32
  // openssl_handle provided by crypto.h
#else
  // openssl_handle provided by crypto.h
#endif

  // Load OpenSSL functions
  void* (*d2i_PrivateKey)(int type, void** a, const unsigned char** pp, long length) =
      JSRT_DLSYM(openssl_handle, "d2i_PrivateKey");
  void* (*d2i_PKCS8_PRIV_KEY_INFO)(void** a, const unsigned char** pp, long length) =
      JSRT_DLSYM(openssl_handle, "d2i_PKCS8_PRIV_KEY_INFO");
  void* (*EVP_PKCS82PKEY)(void* p8) = JSRT_DLSYM(openssl_handle, "EVP_PKCS82PKEY");
  void (*EVP_PKEY_free)(void* pkey) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
  void (*PKCS8_PRIV_KEY_INFO_free)(void* a) = JSRT_DLSYM(openssl_handle, "PKCS8_PRIV_KEY_INFO_free");
  int (*i2d_PrivateKey)(void* a, unsigned char** pp) = JSRT_DLSYM(openssl_handle, "i2d_PrivateKey");

  if (!d2i_PKCS8_PRIV_KEY_INFO || !EVP_PKCS82PKEY || !EVP_PKEY_free || !PKCS8_PRIV_KEY_INFO_free || !i2d_PrivateKey) {
    JS_FreeValue(ctx, crypto_key);
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Required OpenSSL functions not available");
    return create_rejected_promise(ctx, error);
  }

  // Parse PKCS8 data. `type: "pkcs8"` is a hint, not a guarantee: field keys
  // are frequently mislabeled (PKCS#1 body under a PKCS#8 label). Probe the
  // opposite private encoding before giving up, mirroring Node.js.
  const unsigned char* key_ptr = key_data;
  void* p8inf = d2i_PKCS8_PRIV_KEY_INFO(NULL, &key_ptr, key_data_size);
  if (!p8inf) {
    ERR_clear_error();
    key_ptr = key_data;
    void* pkey_p1 = d2i_PrivateKey(6 /* EVP_PKEY_RSA */, NULL, &key_ptr,
                                   (long)key_data_size);
    if (pkey_p1) {
      ERR_clear_error();
      return jsrt_import_pkcs1_key(ctx, key_data, key_data_size, alg,
                                   crypto_key);
    }
    ERR_clear_error();
    JS_FreeValue(ctx, crypto_key);
    JSValue error = jsrt_crypto_throw_error(ctx, "DataError", "Invalid PKCS8 key data");
    return create_rejected_promise(ctx, error);
  }

  // Convert PKCS8 to EVP_PKEY
  void* pkey = EVP_PKCS82PKEY(p8inf);
  PKCS8_PRIV_KEY_INFO_free(p8inf);

  if (!pkey) {
    JS_FreeValue(ctx, crypto_key);
    JSValue error = jsrt_crypto_throw_error(ctx, "DataError", "Failed to parse PKCS8 private key");
    return create_rejected_promise(ctx, error);
  }

  // Convert to DER format for storage
  unsigned char* der_data = NULL;
  int der_len = i2d_PrivateKey(pkey, &der_data);
  if (der_len <= 0 || !der_data) {
    EVP_PKEY_free(pkey);
    JS_FreeValue(ctx, crypto_key);
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to serialize private key");
    return create_rejected_promise(ctx, error);
  }

  // Create a copy of the DER data
  uint8_t* der_copy = malloc(der_len);
  if (!der_copy) {
    EVP_PKEY_free(pkey);
    void (*OPENSSL_free)(void*) = JSRT_DLSYM(openssl_handle, "OPENSSL_free");
    if (OPENSSL_free)
      OPENSSL_free(der_data);
    JS_FreeValue(ctx, crypto_key);
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Memory allocation failed");
    return create_rejected_promise(ctx, error);
  }
  memcpy(der_copy, der_data, der_len);

  // Clean up OpenSSL resources
  EVP_PKEY_free(pkey);
  void (*OPENSSL_free)(void*) = JSRT_DLSYM(openssl_handle, "OPENSSL_free");
  if (OPENSSL_free)
    OPENSSL_free(der_data);

  // Set key properties
  JS_SetPropertyStr(ctx, crypto_key, "type", JS_NewString(ctx, "private"));
  int modulus_bits = jsrt_rsa_der_bits(der_copy, (size_t)der_len);
  JSValue key_buffer = JS_NewArrayBufferCopy(ctx, der_copy, der_len);
  free(der_copy);
  JS_SetPropertyStr(ctx, crypto_key, "__keyData", key_buffer);
  if (modulus_bits > 0) JS_SetPropertyStr(ctx, crypto_key, "modulusLength", JS_NewInt32(ctx, modulus_bits));

  JSRT_Debug("JSRT_Crypto: Successfully imported PKCS8 private key (%d bytes)", der_len);
  return create_resolved_promise(ctx, crypto_key);
}

// Export public key in SPKI format
JSValue jsrt_export_spki_key(JSContext* ctx, const uint8_t* key_data, size_t key_data_size) {
  // Public keys are stored internally as SPKI DER, so a plain copy is enough.
  // Private keys (`__keyData` holds type-specific PKCS#1 DER for RSA) are
  // converted by re-serializing the parsed key via i2d_PUBKEY, which Node.js
  // relies on for createPublicKey(privateKey).
  int (*i2d_PUBKEY)(void* a, unsigned char** pp) = JSRT_DLSYM(openssl_handle, "i2d_PUBKEY");
  void* (*d2i_AutoPrivateKey)(void** a, const unsigned char** pp, long length) =
      JSRT_DLSYM(openssl_handle, "d2i_AutoPrivateKey");
  void* (*d2i_PUBKEY)(void** a, const unsigned char** pp, long length) =
      JSRT_DLSYM(openssl_handle, "d2i_PUBKEY");
  void (*EVP_PKEY_free)(void* pkey) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
  if (key_data_size > 2 && key_data[0] == 0x30 && i2d_PUBKEY && d2i_AutoPrivateKey &&
      EVP_PKEY_free) {
    // Probe SPKI first; PrivateKeyInfo/RSAPrivateKey fall through to the
    // private-key path below.
    const unsigned char* q = key_data;
    void* probe = d2i_PUBKEY ? d2i_PUBKEY(NULL, &q, (long)key_data_size) : NULL;
    if (probe) {
      EVP_PKEY_free(probe);
      uint8_t* spki_data = malloc(key_data_size);
      if (!spki_data) {
        JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Memory allocation failed");
        return create_rejected_promise(ctx, error);
      }
      memcpy(spki_data, key_data, key_data_size);
      JSValue result = JS_NewArrayBuffer(ctx, spki_data, key_data_size, NULL, NULL, 0);
      JSRT_Debug("JSRT_Crypto: Successfully exported SPKI public key (%zu bytes)", key_data_size);
      return create_resolved_promise(ctx, result);
    }
    ERR_clear_error();
    const unsigned char* r = key_data;
    void* pkey = d2i_AutoPrivateKey(NULL, &r, (long)key_data_size);
    if (pkey) {
      unsigned char* der = NULL;
      int der_len = i2d_PUBKEY(pkey, &der);
      EVP_PKEY_free(pkey);
      if (der_len > 0 && der) {
        JSValue result = JS_NewArrayBuffer(ctx, der, (size_t)der_len, jsrt_subtle_buf_free, NULL, 0);
        JSRT_Debug("JSRT_Crypto: Successfully derived SPKI public key (%d bytes)", der_len);
        return create_resolved_promise(ctx, result);
      }
    }
    ERR_clear_error();
  }

  // Fallback: treat the buffer as already-SPKI data
  // Create a copy of the key data
  uint8_t* spki_data = malloc(key_data_size);
  if (!spki_data) {
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Memory allocation failed");
    return create_rejected_promise(ctx, error);
  }
  memcpy(spki_data, key_data, key_data_size);

  JSValue result = JS_NewArrayBuffer(ctx, spki_data, key_data_size, NULL, NULL, 0);
  JSRT_Debug("JSRT_Crypto: Successfully exported SPKI public key (%zu bytes)", key_data_size);
  return create_resolved_promise(ctx, result);
}

// Export private key in PKCS8 format
JSValue jsrt_export_pkcs8_key(JSContext* ctx, const uint8_t* key_data, size_t key_data_size) {
  // Get OpenSSL handle
#ifdef _WIN32
  // openssl_handle provided by crypto.h
#else
  // openssl_handle provided by crypto.h
#endif

  // Load OpenSSL functions for converting DER private key to PKCS8
  void* (*d2i_PrivateKey)(int type, void** a, const unsigned char** pp, long length) =
      JSRT_DLSYM(openssl_handle, "d2i_PrivateKey");
  void* (*EVP_PKEY2PKCS8)(void* pkey) = JSRT_DLSYM(openssl_handle, "EVP_PKEY2PKCS8");
  int (*i2d_PKCS8_PRIV_KEY_INFO)(void* a, unsigned char** pp) = JSRT_DLSYM(openssl_handle, "i2d_PKCS8_PRIV_KEY_INFO");
  void (*EVP_PKEY_free)(void* pkey) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
  void (*PKCS8_PRIV_KEY_INFO_free)(void* a) = JSRT_DLSYM(openssl_handle, "PKCS8_PRIV_KEY_INFO_free");

  if (!d2i_PrivateKey || !EVP_PKEY2PKCS8 || !i2d_PKCS8_PRIV_KEY_INFO || !EVP_PKEY_free || !PKCS8_PRIV_KEY_INFO_free) {
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Required OpenSSL functions not available");
    return create_rejected_promise(ctx, error);
  }

  // Parse the DER private key. `__keyData` holds PKCS#1 RSAPrivateKey DER for
  // RSA (BoringSSL i2d_PrivateKey serializes the type-specific form), but the
  // buffer may also already be PKCS#8 (import stores what it parsed).
  // BoringSSL's d2i_PrivateKey(type=0) fails PKCS#1 input via its PKCS#8
  // fallback (EVP_PKEY_id(...) != 0 => EVP_R_DIFFERENT_KEY_TYPES), so probe
  // the encoding explicitly instead of relying on the ambiguous type=0.
  const unsigned char* key_ptr = key_data;
  void* pkey = NULL;
  {
    // PKCS#8 PrivateKeyInfo starts with SEQUENCE { INTEGER version=0, ... }.
    if (key_data_size > 2 && key_data[0] == 0x30) {
      pkey = d2i_PrivateKey(0 /* EVP_PKEY_NONE */, NULL, &key_ptr,
                            (long)key_data_size);
    }
    if (!pkey) {
      ERR_clear_error();
      key_ptr = key_data;
      pkey = d2i_PrivateKey(6 /* EVP_PKEY_RSA */, NULL, &key_ptr,
                            (long)key_data_size);
    }
    if (!pkey) {
      ERR_clear_error();
      key_ptr = key_data;
      // Last resort: type-specific auto-detect (BoringSSL d2i_AutoPrivateKey
      // also tries PKCS#8 first, then falls back by element count).
      pkey = d2i_AutoPrivateKey(NULL, &key_ptr, (long)key_data_size);
    }
  }
  if (!pkey) {
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to parse private key");
    return create_rejected_promise(ctx, error);
  }

  // Convert to PKCS8
  void* p8inf = EVP_PKEY2PKCS8(pkey);
  if (!p8inf) {
    EVP_PKEY_free(pkey);
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to convert to PKCS8 format");
    return create_rejected_promise(ctx, error);
  }

  // Serialize PKCS8 to DER
  unsigned char* pkcs8_data = NULL;
  int pkcs8_len = i2d_PKCS8_PRIV_KEY_INFO(p8inf, &pkcs8_data);
  if (pkcs8_len <= 0 || !pkcs8_data) {
    PKCS8_PRIV_KEY_INFO_free(p8inf);
    EVP_PKEY_free(pkey);
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Failed to serialize PKCS8 key");
    return create_rejected_promise(ctx, error);
  }

  // Create a copy for JavaScript
  uint8_t* pkcs8_copy = malloc(pkcs8_len);
  if (!pkcs8_copy) {
    void (*OPENSSL_free)(void*) = JSRT_DLSYM(openssl_handle, "OPENSSL_free");
    if (OPENSSL_free)
      OPENSSL_free(pkcs8_data);
    PKCS8_PRIV_KEY_INFO_free(p8inf);
    EVP_PKEY_free(pkey);
    JSValue error = jsrt_crypto_throw_error(ctx, "OperationError", "Memory allocation failed");
    return create_rejected_promise(ctx, error);
  }
  memcpy(pkcs8_copy, pkcs8_data, pkcs8_len);

  // Clean up OpenSSL resources
  void (*OPENSSL_free)(void*) = JSRT_DLSYM(openssl_handle, "OPENSSL_free");
  if (OPENSSL_free)
    OPENSSL_free(pkcs8_data);
  PKCS8_PRIV_KEY_INFO_free(p8inf);
  EVP_PKEY_free(pkey);

  JSValue result = JS_NewArrayBuffer(ctx, pkcs8_copy, pkcs8_len, NULL, NULL, 0);
  JSRT_Debug("JSRT_Crypto: Successfully exported PKCS8 private key (%d bytes)", pkcs8_len);
  return create_resolved_promise(ctx, result);
}

// Helper function to extract integer from Big-endian bytes and base64url encode
static JSValue bigint_to_base64url_string(JSContext* ctx, const uint8_t* data, size_t len) {
  // Remove leading zeros
  while (len > 1 && data[0] == 0) {
    data++;
    len--;
  }

  size_t encoded_len;
  char* encoded = base64url_encode(data, len, &encoded_len);
  if (!encoded) {
    return JS_ThrowOutOfMemory(ctx);
  }

  JSValue result = JS_NewStringLen(ctx, encoded, encoded_len);
  free(encoded);
  return result;
}

// Helper function to decode base64url string to bytes
static uint8_t* base64url_string_to_bigint(JSContext* ctx, JSValue str_val, size_t* out_len) {
  const char* str = JS_ToCString(ctx, str_val);
  if (!str)
    return NULL;

  size_t str_len = strlen(str);
  uint8_t* result = base64url_decode(str, str_len, out_len);

  JS_FreeCString(ctx, str);
  return result;
}

// Convert base64url string to binary data (same as bigint but clearer naming)
static uint8_t* base64url_string_to_binary(JSContext* ctx, JSValue str_val, size_t* out_len) {
  return base64url_string_to_bigint(ctx, str_val, out_len);
}

// JWK import implementation for RSA keys
static JSValue jsrt_import_jwk_rsa_key(JSContext* ctx, JSValue jwk_obj, jsrt_crypto_algorithm_t alg, JSValue crypto_key,
                                       bool extractable, JSValue usages) {
#ifdef _WIN32
  // openssl_handle provided by crypto.h
#else
  // openssl_handle provided by crypto.h
#endif

  // Get required parameters: n (modulus), e (exponent)
  JSValue n_val = JS_GetPropertyStr(ctx, jwk_obj, "n");
  JSValue e_val = JS_GetPropertyStr(ctx, jwk_obj, "e");

  if (JS_IsUndefined(n_val) || JS_IsUndefined(e_val)) {
    JS_FreeValue(ctx, n_val);
    JS_FreeValue(ctx, e_val);
    return jsrt_crypto_throw_error(ctx, "DataError", "Missing required RSA parameters 'n' or 'e'");
  }

  // Decode base64url parameters
  size_t n_len, e_len;
  uint8_t* n_data = base64url_string_to_bigint(ctx, n_val, &n_len);
  uint8_t* e_data = base64url_string_to_bigint(ctx, e_val, &e_len);

  JS_FreeValue(ctx, n_val);
  JS_FreeValue(ctx, e_val);

  if (!n_data || !e_data) {
    if (n_data)
      free(n_data);
    if (e_data)
      free(e_data);
    JSValue error = jsrt_crypto_throw_error(ctx, "DataError", "Invalid base64url encoding in RSA parameters");
    return create_rejected_promise(ctx, error);
  }

  // Load OpenSSL functions
  void* (*EVP_PKEY_new)(void) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_new");
  void* (*RSA_new)(void) = JSRT_DLSYM(openssl_handle, "RSA_new");
  void* (*BN_bin2bn)(const unsigned char*, int, void*) = JSRT_DLSYM(openssl_handle, "BN_bin2bn");
  int (*RSA_set0_key)(void*, void*, void*, void*) = JSRT_DLSYM(openssl_handle, "RSA_set0_key");
  int (*EVP_PKEY_assign)(void*, int, void*) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_assign");

  if (!EVP_PKEY_new || !RSA_new || !BN_bin2bn || !RSA_set0_key || !EVP_PKEY_assign) {
    free(n_data);
    free(e_data);
    return jsrt_crypto_throw_error(ctx, "NotSupportedError", "Missing OpenSSL RSA functions");
  }

  // Create RSA structure
  void* rsa = RSA_new();
  if (!rsa) {
    free(n_data);
    free(e_data);
    return jsrt_crypto_throw_error(ctx, "OperationError", "Failed to create RSA key");
  }

  // Convert byte arrays to BIGNUMs
  void* n_bn = BN_bin2bn(n_data, n_len, NULL);
  void* e_bn = BN_bin2bn(e_data, e_len, NULL);

  free(n_data);
  free(e_data);

  if (!n_bn || !e_bn) {
    // Cleanup BIGNUMs if needed
    void (*RSA_free)(void*) = JSRT_DLSYM(openssl_handle, "RSA_free");
    if (RSA_free)
      RSA_free(rsa);
    return jsrt_crypto_throw_error(ctx, "OperationError", "Failed to convert RSA parameters");
  }

  // Set RSA key parameters (n, e, d)
  if (RSA_set0_key(rsa, n_bn, e_bn, NULL) != 1) {
    void (*RSA_free)(void*) = JSRT_DLSYM(openssl_handle, "RSA_free");
    if (RSA_free)
      RSA_free(rsa);
    return jsrt_crypto_throw_error(ctx, "OperationError", "Failed to set RSA key parameters");
  }

  // Create EVP_PKEY and assign RSA key
  void* pkey = EVP_PKEY_new();
  if (!pkey || EVP_PKEY_assign(pkey, 6 /* EVP_PKEY_RSA */, rsa) != 1) {
    void (*RSA_free)(void*) = JSRT_DLSYM(openssl_handle, "RSA_free");
    void (*EVP_PKEY_free)(void*) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
    if (RSA_free)
      RSA_free(rsa);
    if (pkey && EVP_PKEY_free)
      EVP_PKEY_free(pkey);
    return jsrt_crypto_throw_error(ctx, "OperationError", "Failed to create EVP_PKEY");
  }

  // Serialize key to DER format for storage
  int (*i2d_PUBKEY)(void*, unsigned char**) = JSRT_DLSYM(openssl_handle, "i2d_PUBKEY");
  if (!i2d_PUBKEY) {
    void (*EVP_PKEY_free)(void*) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
    if (EVP_PKEY_free)
      EVP_PKEY_free(pkey);
    return jsrt_crypto_throw_error(ctx, "NotSupportedError", "Missing OpenSSL serialization functions");
  }

  unsigned char* der_data = NULL;
  int der_len = i2d_PUBKEY(pkey, &der_data);
  if (der_len <= 0) {
    void (*EVP_PKEY_free)(void*) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
    if (EVP_PKEY_free)
      EVP_PKEY_free(pkey);
    return jsrt_crypto_throw_error(ctx, "OperationError", "Failed to serialize RSA key");
  }

  // Create copy of DER data
  uint8_t* der_copy = malloc(der_len);
  if (!der_copy) {
    void (*OPENSSL_free)(void*) = JSRT_DLSYM(openssl_handle, "OPENSSL_free");
    void (*EVP_PKEY_free)(void*) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
    if (OPENSSL_free)
      OPENSSL_free(der_data);
    if (EVP_PKEY_free)
      EVP_PKEY_free(pkey);
    return jsrt_crypto_throw_error(ctx, "OperationError", "Memory allocation failed");
  }
  memcpy(der_copy, der_data, der_len);

  // Clean up OpenSSL resources
  void (*OPENSSL_free)(void*) = JSRT_DLSYM(openssl_handle, "OPENSSL_free");
  void (*EVP_PKEY_free)(void*) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
  if (OPENSSL_free)
    OPENSSL_free(der_data);
  if (EVP_PKEY_free)
    EVP_PKEY_free(pkey);

  // Set up crypto key object
  JS_SetPropertyStr(ctx, crypto_key, "type", JS_NewString(ctx, "public"));
  JS_SetPropertyStr(ctx, crypto_key, "extractable", JS_NewBool(ctx, extractable));
  JS_SetPropertyStr(ctx, crypto_key, "usages", JS_DupValue(ctx, usages));

  // Store the DER data
  JSValue key_buffer = JS_NewArrayBufferCopy(ctx, der_copy, der_len);
  free(der_copy);
  JS_SetPropertyStr(ctx, crypto_key, "__keyData", key_buffer);

  return create_resolved_promise(ctx, crypto_key);
}

// ECDSA JWK import implementation
static JSValue jsrt_import_jwk_ec_key(JSContext* ctx, JSValue jwk_obj, jsrt_crypto_algorithm_t alg, JSValue crypto_key,
                                      bool extractable, JSValue usages) {
#ifdef _WIN32
  // openssl_handle provided by crypto.h
#else
  // openssl_handle provided by crypto.h
#endif

  // Get required parameters: crv (curve), x, y coordinates
  JSValue crv_val = JS_GetPropertyStr(ctx, jwk_obj, "crv");
  JSValue x_val = JS_GetPropertyStr(ctx, jwk_obj, "x");
  JSValue y_val = JS_GetPropertyStr(ctx, jwk_obj, "y");

  if (JS_IsUndefined(crv_val) || JS_IsUndefined(x_val) || JS_IsUndefined(y_val)) {
    JS_FreeValue(ctx, crv_val);
    JS_FreeValue(ctx, x_val);
    JS_FreeValue(ctx, y_val);
    return jsrt_crypto_throw_error(ctx, "DataError", "Missing required EC parameters 'crv', 'x' or 'y'");
  }

  const char* crv = JS_ToCString(ctx, crv_val);
  if (!crv) {
    JS_FreeValue(ctx, crv_val);
    JS_FreeValue(ctx, x_val);
    JS_FreeValue(ctx, y_val);
    return jsrt_crypto_throw_error(ctx, "DataError", "Invalid 'crv' parameter in EC JWK");
  }

  // Map curve name to OpenSSL NID
  int curve_nid = 0;
  if (strcmp(crv, "P-256") == 0) {
    curve_nid = 415;  // NID_X9_62_prime256v1
  } else if (strcmp(crv, "P-384") == 0) {
    curve_nid = 715;  // NID_secp384r1
  } else if (strcmp(crv, "P-521") == 0) {
    curve_nid = 716;  // NID_secp521r1
  } else {
    JS_FreeCString(ctx, crv);
    JS_FreeValue(ctx, crv_val);
    JS_FreeValue(ctx, x_val);
    JS_FreeValue(ctx, y_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "DataError", "Unsupported curve in EC JWK");
    return create_rejected_promise(ctx, error);
  }

  JS_FreeCString(ctx, crv);
  JS_FreeValue(ctx, crv_val);

  // Decode base64url coordinates
  size_t x_len, y_len;
  uint8_t* x_data = base64url_string_to_bigint(ctx, x_val, &x_len);
  uint8_t* y_data = base64url_string_to_bigint(ctx, y_val, &y_len);

  JS_FreeValue(ctx, x_val);
  JS_FreeValue(ctx, y_val);

  if (!x_data || !y_data) {
    if (x_data)
      free(x_data);
    if (y_data)
      free(y_data);
    JSValue error = jsrt_crypto_throw_error(ctx, "DataError", "Invalid base64url encoding in EC parameters");
    return create_rejected_promise(ctx, error);
  }

  // Load OpenSSL functions
  void* (*EVP_PKEY_new)(void) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_new");
  void* (*EC_KEY_new_by_curve_name)(int) = JSRT_DLSYM(openssl_handle, "EC_KEY_new_by_curve_name");
  void* (*BN_bin2bn)(const unsigned char*, int, void*) = JSRT_DLSYM(openssl_handle, "BN_bin2bn");
  int (*EC_KEY_set_public_key_affine_coordinates)(void*, const void*, const void*) =
      JSRT_DLSYM(openssl_handle, "EC_KEY_set_public_key_affine_coordinates");
  int (*EVP_PKEY_assign)(void*, int, void*) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_assign");

  if (!EVP_PKEY_new || !EC_KEY_new_by_curve_name || !BN_bin2bn || !EC_KEY_set_public_key_affine_coordinates ||
      !EVP_PKEY_assign) {
    free(x_data);
    free(y_data);
    return jsrt_crypto_throw_error(ctx, "NotSupportedError", "Missing OpenSSL EC functions");
  }

  // Create EC key structure
  void* ec_key = EC_KEY_new_by_curve_name(curve_nid);
  if (!ec_key) {
    free(x_data);
    free(y_data);
    return jsrt_crypto_throw_error(ctx, "OperationError", "Failed to create EC key");
  }

  // Convert coordinates to BIGNUMs
  void* x_bn = BN_bin2bn(x_data, x_len, NULL);
  void* y_bn = BN_bin2bn(y_data, y_len, NULL);

  free(x_data);
  free(y_data);

  if (!x_bn || !y_bn) {
    void (*EC_KEY_free)(void*) = JSRT_DLSYM(openssl_handle, "EC_KEY_free");
    if (EC_KEY_free)
      EC_KEY_free(ec_key);
    return jsrt_crypto_throw_error(ctx, "OperationError", "Failed to convert EC coordinates");
  }

  // Set public key coordinates
  if (EC_KEY_set_public_key_affine_coordinates(ec_key, x_bn, y_bn) != 1) {
    void (*EC_KEY_free)(void*) = JSRT_DLSYM(openssl_handle, "EC_KEY_free");
    void (*BN_free)(void*) = JSRT_DLSYM(openssl_handle, "BN_free");
    if (EC_KEY_free)
      EC_KEY_free(ec_key);
    if (BN_free) {
      BN_free(x_bn);
      BN_free(y_bn);
    }
    return jsrt_crypto_throw_error(ctx, "OperationError", "Failed to set EC public key coordinates");
  }

  // BIGNUMs are now owned by EC_KEY, don't free them manually

  // Create EVP_PKEY and assign EC key
  void* pkey = EVP_PKEY_new();
  if (!pkey || EVP_PKEY_assign(pkey, 408 /* EVP_PKEY_EC */, ec_key) != 1) {
    void (*EC_KEY_free)(void*) = JSRT_DLSYM(openssl_handle, "EC_KEY_free");
    void (*EVP_PKEY_free)(void*) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
    if (EC_KEY_free)
      EC_KEY_free(ec_key);
    if (pkey && EVP_PKEY_free)
      EVP_PKEY_free(pkey);
    return jsrt_crypto_throw_error(ctx, "OperationError", "Failed to create EVP_PKEY");
  }

  // Serialize key to DER format for storage
  int (*i2d_PUBKEY)(void*, unsigned char**) = JSRT_DLSYM(openssl_handle, "i2d_PUBKEY");
  if (!i2d_PUBKEY) {
    void (*EVP_PKEY_free)(void*) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
    if (EVP_PKEY_free)
      EVP_PKEY_free(pkey);
    return jsrt_crypto_throw_error(ctx, "NotSupportedError", "Missing OpenSSL serialization functions");
  }

  unsigned char* der_data = NULL;
  int der_len = i2d_PUBKEY(pkey, &der_data);
  if (der_len <= 0) {
    void (*EVP_PKEY_free)(void*) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
    if (EVP_PKEY_free)
      EVP_PKEY_free(pkey);
    return jsrt_crypto_throw_error(ctx, "OperationError", "Failed to serialize EC key");
  }

  // Create copy of DER data
  uint8_t* der_copy = malloc(der_len);
  if (!der_copy) {
    void (*OPENSSL_free)(void*) = JSRT_DLSYM(openssl_handle, "OPENSSL_free");
    void (*EVP_PKEY_free)(void*) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
    if (OPENSSL_free)
      OPENSSL_free(der_data);
    if (EVP_PKEY_free)
      EVP_PKEY_free(pkey);
    return jsrt_crypto_throw_error(ctx, "OperationError", "Memory allocation failed");
  }
  memcpy(der_copy, der_data, der_len);

  // Clean up OpenSSL resources
  void (*OPENSSL_free)(void*) = JSRT_DLSYM(openssl_handle, "OPENSSL_free");
  void (*EVP_PKEY_free)(void*) = JSRT_DLSYM(openssl_handle, "EVP_PKEY_free");
  if (OPENSSL_free)
    OPENSSL_free(der_data);
  if (EVP_PKEY_free)
    EVP_PKEY_free(pkey);

  // Set up crypto key object
  JS_SetPropertyStr(ctx, crypto_key, "type", JS_NewString(ctx, "public"));
  JS_SetPropertyStr(ctx, crypto_key, "extractable", JS_NewBool(ctx, extractable));
  JS_SetPropertyStr(ctx, crypto_key, "usages", JS_DupValue(ctx, usages));

  // Update algorithm object with namedCurve
  JSValue algorithm = JS_GetPropertyStr(ctx, crypto_key, "algorithm");
  if (!JS_IsUndefined(algorithm)) {
    const char* curve_name = NULL;
    if (curve_nid == 415)
      curve_name = "P-256";
    else if (curve_nid == 715)
      curve_name = "P-384";
    else if (curve_nid == 716)
      curve_name = "P-521";

    if (curve_name) {
      JS_SetPropertyStr(ctx, algorithm, "namedCurve", JS_NewString(ctx, curve_name));
    }
    JS_FreeValue(ctx, algorithm);
  }

  // Store the DER data
  JSValue key_buffer = JS_NewArrayBufferCopy(ctx, der_copy, der_len);
  free(der_copy);
  JS_SetPropertyStr(ctx, crypto_key, "__keyData", key_buffer);

  return create_resolved_promise(ctx, crypto_key);
}

// Symmetric key (oct) JWK import implementation
static JSValue jsrt_import_jwk_oct_key(JSContext* ctx, JSValue jwk_obj, jsrt_crypto_algorithm_t alg, JSValue crypto_key,
                                       bool extractable, JSValue usages) {
  // Get required parameter: k (key value)
  JSValue k_val = JS_GetPropertyStr(ctx, jwk_obj, "k");
  if (JS_IsUndefined(k_val)) {
    JS_FreeValue(ctx, k_val);
    return jsrt_crypto_throw_error(ctx, "DataError", "Missing required 'k' parameter in symmetric JWK");
  }

  // Decode base64url key data
  size_t k_len;
  uint8_t* k_data = base64url_string_to_binary(ctx, k_val, &k_len);

  JS_FreeValue(ctx, k_val);

  if (!k_data) {
    JSValue error = jsrt_crypto_throw_error(ctx, "DataError", "Invalid base64url encoding in symmetric key");
    return create_rejected_promise(ctx, error);
  }

  // Validate key length for HMAC
  if (alg == JSRT_CRYPTO_ALG_HMAC) {
    // HMAC keys should be at least 16 bytes for security
    if (k_len < 16) {
      free(k_data);
      JSValue error = jsrt_crypto_throw_error(ctx, "DataError", "HMAC key too short (minimum 16 bytes)");
      return create_rejected_promise(ctx, error);
    }
  }

  // For AES, validate key length
  if (alg == JSRT_CRYPTO_ALG_AES_CBC || alg == JSRT_CRYPTO_ALG_AES_GCM || alg == JSRT_CRYPTO_ALG_AES_CTR) {
    if (k_len != 16 && k_len != 24 && k_len != 32) {
      free(k_data);
      JSValue error = jsrt_crypto_throw_error(ctx, "DataError", "Invalid AES key length (must be 16, 24, or 32 bytes)");
      return create_rejected_promise(ctx, error);
    }
  }

  // Create copy of key data for storage
  uint8_t* key_copy = malloc(k_len);
  if (!key_copy) {
    free(k_data);
    return jsrt_crypto_throw_error(ctx, "OperationError", "Memory allocation failed");
  }
  memcpy(key_copy, k_data, k_len);
  free(k_data);

  // Set up crypto key object
  JS_SetPropertyStr(ctx, crypto_key, "type", JS_NewString(ctx, "secret"));
  JS_SetPropertyStr(ctx, crypto_key, "extractable", JS_NewBool(ctx, extractable));
  JS_SetPropertyStr(ctx, crypto_key, "usages", JS_DupValue(ctx, usages));

  // Store the raw key data
  JSValue key_buffer = JS_NewArrayBuffer(ctx, key_copy, k_len, NULL, NULL, 0);
  JS_SetPropertyStr(ctx, crypto_key, "__keyData", key_buffer);

  return create_resolved_promise(ctx, crypto_key);
}

// JWK import implementation
JSValue jsrt_import_jwk_key(JSContext* ctx, JSValue jwk_object, jsrt_crypto_algorithm_t alg, JSValue crypto_key) {
  // Get extractable and usages from crypto_key
  JSValue extractable_val = JS_GetPropertyStr(ctx, crypto_key, "extractable");
  JSValue usages_val = JS_GetPropertyStr(ctx, crypto_key, "usages");

  bool extractable = JS_ToBool(ctx, extractable_val);

  JS_FreeValue(ctx, extractable_val);

  // Get key type from JWK
  JSValue kty_val = JS_GetPropertyStr(ctx, jwk_object, "kty");
  if (JS_IsUndefined(kty_val)) {
    JS_FreeValue(ctx, usages_val);
    JS_FreeValue(ctx, kty_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "DataError", "Missing required 'kty' parameter in JWK");
    return create_rejected_promise(ctx, error);
  }

  const char* kty = JS_ToCString(ctx, kty_val);
  if (!kty) {
    JS_FreeValue(ctx, usages_val);
    JS_FreeValue(ctx, kty_val);
    JSValue error = jsrt_crypto_throw_error(ctx, "DataError", "Invalid 'kty' parameter in JWK");
    return create_rejected_promise(ctx, error);
  }

  JSValue result;

  if (strcmp(kty, "RSA") == 0) {
    // Handle RSA keys
    if (alg != JSRT_CRYPTO_ALG_RSA_OAEP && alg != JSRT_CRYPTO_ALG_RSASSA_PKCS1_V1_5 && alg != JSRT_CRYPTO_ALG_RSA_PSS) {
      JSValue error = jsrt_crypto_throw_error(ctx, "DataError", "Algorithm mismatch: expected RSA algorithm");
      result = create_rejected_promise(ctx, error);
    } else {
      result = jsrt_import_jwk_rsa_key(ctx, jwk_object, alg, crypto_key, extractable, usages_val);
    }
  } else if (strcmp(kty, "EC") == 0) {
    // Handle ECDSA keys
    if (alg != JSRT_CRYPTO_ALG_ECDSA && alg != JSRT_CRYPTO_ALG_ECDH) {
      JSValue error = jsrt_crypto_throw_error(ctx, "DataError", "Algorithm mismatch: expected ECDSA or ECDH algorithm");
      result = create_rejected_promise(ctx, error);
    } else {
      result = jsrt_import_jwk_ec_key(ctx, jwk_object, alg, crypto_key, extractable, usages_val);
    }
  } else if (strcmp(kty, "oct") == 0) {
    // Handle symmetric keys
    if (alg != JSRT_CRYPTO_ALG_HMAC && alg != JSRT_CRYPTO_ALG_AES_CBC && alg != JSRT_CRYPTO_ALG_AES_GCM &&
        alg != JSRT_CRYPTO_ALG_AES_CTR) {
      JSValue error = jsrt_crypto_throw_error(ctx, "DataError", "Algorithm mismatch: expected HMAC or AES algorithm");
      result = create_rejected_promise(ctx, error);
    } else {
      result = jsrt_import_jwk_oct_key(ctx, jwk_object, alg, crypto_key, extractable, usages_val);
    }
  } else {
    JSValue error = jsrt_crypto_throw_error(ctx, "DataError", "Unsupported key type in JWK");
    result = create_rejected_promise(ctx, error);
  }

  JS_FreeCString(ctx, kty);
  JS_FreeValue(ctx, kty_val);
  JS_FreeValue(ctx, usages_val);

  return result;
}

// JWK export implementation
JSValue jsrt_export_jwk_key(JSContext* ctx, JSValue crypto_key) {
  // TODO: Implement JWK export
  return jsrt_crypto_throw_error(ctx, "NotSupportedError", "JWK export not yet implemented");
}

// Create SubtleCrypto object
JSValue JSRT_CreateSubtleCrypto(JSContext* ctx) {
  JSValue subtle = JS_NewObject(ctx);

  // Add methods to subtle crypto object
  JS_SetPropertyStr(ctx, subtle, "digest", JS_NewCFunction(ctx, jsrt_subtle_digest, "digest", 2));
  JS_SetPropertyStr(ctx, subtle, "encrypt", JS_NewCFunction(ctx, jsrt_subtle_encrypt, "encrypt", 3));
  JS_SetPropertyStr(ctx, subtle, "decrypt", JS_NewCFunction(ctx, jsrt_subtle_decrypt, "decrypt", 3));
  JS_SetPropertyStr(ctx, subtle, "sign", JS_NewCFunction(ctx, jsrt_subtle_sign, "sign", 3));
  JS_SetPropertyStr(ctx, subtle, "verify", JS_NewCFunction(ctx, jsrt_subtle_verify, "verify", 4));
  JS_SetPropertyStr(ctx, subtle, "generateKey", JS_NewCFunction(ctx, jsrt_subtle_generateKey, "generateKey", 3));
  JS_SetPropertyStr(ctx, subtle, "importKey", JS_NewCFunction(ctx, jsrt_subtle_importKey, "importKey", 5));
  JS_SetPropertyStr(ctx, subtle, "exportKey", JS_NewCFunction(ctx, jsrt_subtle_exportKey, "exportKey", 2));
  JS_SetPropertyStr(ctx, subtle, "deriveKey", JS_NewCFunction(ctx, jsrt_subtle_deriveKey, "deriveKey", 5));
  JS_SetPropertyStr(ctx, subtle, "deriveBits", JS_NewCFunction(ctx, jsrt_subtle_deriveBits, "deriveBits", 3));

  return subtle;
}

// Setup SubtleCrypto in runtime (called from main crypto setup)
void JSRT_SetupSubtleCrypto(JSRT_Runtime* rt) {
  JSRT_Debug("JSRT_SetupSubtleCrypto: initializing SubtleCrypto API");
}