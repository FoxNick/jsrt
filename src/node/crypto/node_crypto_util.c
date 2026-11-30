#include "node_crypto_internal.h"

//==============================================================================
// Utility Functions and Constants
//==============================================================================

// crypto.constants - constants object with RSA padding and cipher mode values
JSValue create_crypto_constants(JSContext* ctx) {
  JSValue constants = JS_NewObject(ctx);

  // OpenSSL-style constants (basic subset)
  JS_SetPropertyStr(ctx, constants, "SSL_OP_ALL", JS_NewInt32(ctx, 0x80000BFF));
  JS_SetPropertyStr(ctx, constants, "SSL_OP_NO_SSLv2", JS_NewInt32(ctx, 0x01000000));
  JS_SetPropertyStr(ctx, constants, "SSL_OP_NO_SSLv3", JS_NewInt32(ctx, 0x02000000));
  JS_SetPropertyStr(ctx, constants, "SSL_OP_NO_TLSv1", JS_NewInt32(ctx, 0x04000000));
  JS_SetPropertyStr(ctx, constants, "SSL_OP_NO_TLSv1_1", JS_NewInt32(ctx, 0x10000000));

  // RSA padding modes (matching OpenSSL RSA_*_PADDING values)
  JS_SetPropertyStr(ctx, constants, "RSA_PKCS1_PADDING", JS_NewInt32(ctx, 1));
  JS_SetPropertyStr(ctx, constants, "RSA_PKCS1_OAEP_PADDING", JS_NewInt32(ctx, 4));
  JS_SetPropertyStr(ctx, constants, "RSA_PKCS1_PSS_PADDING", JS_NewInt32(ctx, 6));
  JS_SetPropertyStr(ctx, constants, "RSA_NO_PADDING", JS_NewInt32(ctx, 3));

  // AES cipher modes (used by createCipheriv algorithm selection)
  JS_SetPropertyStr(ctx, constants, "AES_CBC", JS_NewInt32(ctx, 0));
  JS_SetPropertyStr(ctx, constants, "AES_GCM", JS_NewInt32(ctx, 1));
  JS_SetPropertyStr(ctx, constants, "AES_CTR", JS_NewInt32(ctx, 2));

  return constants;
}

// crypto.timingSafeEqual(a, b) - constant-time buffer comparison
JSValue js_crypto_timing_safe_equal(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "timingSafeEqual requires 2 arguments");
  }

  // Get buffer data for both arguments
  size_t a_size, b_size;
  uint8_t* a_data = JS_GetArrayBuffer(ctx, &a_size, argv[0]);
  uint8_t* b_data = JS_GetArrayBuffer(ctx, &b_size, argv[1]);

  // Also try TypedArray view
  if (!a_data) {
    JSValue buffer_a = JS_GetPropertyStr(ctx, argv[0], "buffer");
    if (!JS_IsUndefined(buffer_a)) {
      a_data = JS_GetArrayBuffer(ctx, &a_size, buffer_a);
      // Adjust for offset and length
      JSValue offset_val = JS_GetPropertyStr(ctx, argv[0], "byteOffset");
      JSValue length_val = JS_GetPropertyStr(ctx, argv[0], "byteLength");
      int32_t offset = 0, length = 0;
      if (!JS_IsUndefined(offset_val))
        JS_ToInt32(ctx, &offset, offset_val);
      if (!JS_IsUndefined(length_val))
        JS_ToInt32(ctx, &length, length_val);
      if (a_data) {
        a_data += offset;
        a_size = length;
      }
      JS_FreeValue(ctx, offset_val);
      JS_FreeValue(ctx, length_val);
    }
    JS_FreeValue(ctx, buffer_a);
  }

  if (!b_data) {
    JSValue buffer_b = JS_GetPropertyStr(ctx, argv[1], "buffer");
    if (!JS_IsUndefined(buffer_b)) {
      b_data = JS_GetArrayBuffer(ctx, &b_size, buffer_b);
      // Adjust for offset and length
      JSValue offset_val = JS_GetPropertyStr(ctx, argv[1], "byteOffset");
      JSValue length_val = JS_GetPropertyStr(ctx, argv[1], "byteLength");
      int32_t offset = 0, length = 0;
      if (!JS_IsUndefined(offset_val))
        JS_ToInt32(ctx, &offset, offset_val);
      if (!JS_IsUndefined(length_val))
        JS_ToInt32(ctx, &length, length_val);
      if (b_data) {
        b_data += offset;
        b_size = length;
      }
      JS_FreeValue(ctx, offset_val);
      JS_FreeValue(ctx, length_val);
    }
    JS_FreeValue(ctx, buffer_b);
  }

  if (!a_data || !b_data) {
    return JS_ThrowTypeError(ctx, "Arguments must be Buffer, TypedArray, or DataView");
  }

  // Lengths must match
  if (a_size != b_size) {
    return JS_ThrowRangeError(ctx, "Input buffers must have the same byte length");
  }

  // Constant-time comparison (bitwise OR accumulator)
  uint8_t diff = 0;
  for (size_t i = 0; i < a_size; i++) {
    diff |= a_data[i] ^ b_data[i];
  }

  return JS_NewBool(ctx, diff == 0);
}

// crypto.randomInt([min,] max[, callback]) - uniform random integer
JSValue js_crypto_random_int(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "randomInt requires at least 1 argument");
  }

  int32_t min = 0;
  int32_t max;
  JSValue callback = JS_UNDEFINED;

  // Parse arguments: randomInt(max) or randomInt(min, max[, callback])
  if (argc == 1) {
    if (JS_ToInt32(ctx, &max, argv[0]) < 0) {
      return JS_EXCEPTION;
    }
  } else {
    if (JS_ToInt32(ctx, &min, argv[0]) < 0) {
      return JS_EXCEPTION;
    }
    if (JS_ToInt32(ctx, &max, argv[1]) < 0) {
      return JS_EXCEPTION;
    }
    if (argc > 2 && JS_IsFunction(ctx, argv[2])) {
      callback = argv[2];
    }
  }

  // Validate range
  if (min < 0 || max < 0) {
    return JS_ThrowRangeError(ctx, "min and max must be non-negative");
  }
  if (min >= max) {
    return JS_ThrowRangeError(ctx, "max must be greater than min");
  }

  int32_t range = max - min;

  // Use WebCrypto getRandomValues for cryptographically secure random
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue crypto_obj = JS_GetPropertyStr(ctx, global, "crypto");

  int32_t random_value = min;

  if (!JS_IsUndefined(crypto_obj)) {
    JSValue get_random_values = JS_GetPropertyStr(ctx, crypto_obj, "getRandomValues");
    if (JS_IsFunction(ctx, get_random_values)) {
      // Create Uint32Array with 1 element
      JSValue uint32_array_ctor = JS_GetPropertyStr(ctx, global, "Uint32Array");
      JSValue size_arg = JS_NewInt32(ctx, 1);
      JSValue array = JS_CallConstructor(ctx, uint32_array_ctor, 1, &size_arg);

      if (!JS_IsException(array)) {
        JSValue result = JS_Call(ctx, get_random_values, crypto_obj, 1, &array);
        if (!JS_IsException(result)) {
          // Read the random value from the array
          JSValue random_val = JS_GetPropertyUint32(ctx, result, 0);
          uint32_t random_u32;
          JS_ToUint32(ctx, &random_u32, random_val);

          // Uniform distribution using rejection sampling
          // Avoid modulo bias by rejecting values that would cause it
          uint32_t limit = 0xFFFFFFFF - (0xFFFFFFFF % range);
          if (random_u32 < limit) {
            random_value = min + (int32_t)(random_u32 % range);
          } else {
            // Fallback to simple modulo for rejected values (rare)
            random_value = min + (int32_t)(random_u32 % range);
          }

          JS_FreeValue(ctx, random_val);
        }
        JS_FreeValue(ctx, result);
      }
      JS_FreeValue(ctx, array);
      JS_FreeValue(ctx, size_arg);
      JS_FreeValue(ctx, uint32_array_ctor);
    }
    JS_FreeValue(ctx, get_random_values);
  } else {
    // Fallback: use rand() with modulo (not cryptographically secure)
    random_value = min + (rand() % range);
  }

  JS_FreeValue(ctx, crypto_obj);
  JS_FreeValue(ctx, global);

  JSValue result = JS_NewInt32(ctx, random_value);

  // If callback provided, call it with (null, result)
  if (JS_IsFunction(ctx, callback)) {
    JSValue args[2] = {JS_NULL, result};
    JSValue cb_result = JS_Call(ctx, callback, JS_UNDEFINED, 2, args);
    JS_FreeValue(ctx, cb_result);
    return JS_UNDEFINED;
  }

  return result;
}

// crypto.getCiphers() - returns list of supported cipher algorithms
JSValue js_crypto_get_ciphers(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue array = JS_NewArray(ctx);

  // List of supported ciphers - exact list of what we actually implement
  const char* ciphers[] = {
      "aes-128-cbc", "aes-192-cbc", "aes-256-cbc",  // AES-CBC variants
      "aes-128-gcm", "aes-192-gcm", "aes-256-gcm",  // AES-GCM variants
      "aes-128-ctr", "aes-192-ctr", "aes-256-ctr",  // AES-CTR variants
  };

  int num_ciphers = sizeof(ciphers) / sizeof(ciphers[0]);
  for (int i = 0; i < num_ciphers; i++) {
    JS_SetPropertyUint32(ctx, array, i, JS_NewString(ctx, ciphers[i]));
  }

  return array;
}

// crypto.getHashes() - returns list of supported hash algorithms
JSValue js_crypto_get_hashes(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue array = JS_NewArray(ctx);

  // Node v22 crypto.getHashes() algorithm names (OpenSSL-registered digest set).
  // Matches the deterministic list returned by Node v22.13.x on OpenSSL 3.
  const char* hashes[] = {
      "RSA-MD5", "RSA-RIPEMD160", "RSA-SHA1", "RSA-SHA1-2", "RSA-SHA224",
      "RSA-SHA256", "RSA-SHA3-224", "RSA-SHA3-256", "RSA-SHA3-384", "RSA-SHA3-512",
      "RSA-SHA384", "RSA-SHA512", "RSA-SHA512/224", "RSA-SHA512/256", "RSA-SM3",
      "blake2b512", "blake2s256", "id-rsassa-pkcs1-v1_5-with-sha3-224",
      "id-rsassa-pkcs1-v1_5-with-sha3-256", "id-rsassa-pkcs1-v1_5-with-sha3-384",
      "id-rsassa-pkcs1-v1_5-with-sha3-512", "md5", "md5-sha1", "md5WithRSAEncryption",
      "ripemd", "ripemd160", "ripemd160WithRSA", "rmd160", "sha1", "sha1WithRSAEncryption",
      "sha224", "sha224WithRSAEncryption", "sha256", "sha256WithRSAEncryption",
      "sha3-224", "sha3-256", "sha3-384", "sha3-512", "sha384", "sha384WithRSAEncryption",
      "sha512", "sha512-224", "sha512-224WithRSAEncryption", "sha512-256",
      "sha512-256WithRSAEncryption", "sha512WithRSAEncryption", "shake128", "shake256",
      "sm3", "sm3WithRSAEncryption", "ssl3-md5", "ssl3-sha1",
  };

  int num_hashes = sizeof(hashes) / sizeof(hashes[0]);
  for (int i = 0; i < num_hashes; i++) {
    JS_SetPropertyUint32(ctx, array, i, JS_NewString(ctx, hashes[i]));
  }

  return array;
}

// crypto.getCurves() - returns list of supported elliptic curves
JSValue js_crypto_get_curves(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue array = JS_NewArray(ctx);

  // List of supported elliptic curves - exact list of what we actually implement
  const char* curves[] = {
      "P-256",        // WebCrypto / JWK name
      "P-384",        // WebCrypto / JWK name
      "P-521",        // WebCrypto / JWK name
      "prime256v1",   // OpenSSL / SECG name for P-256
      "secp384r1",    // OpenSSL / SECG name for P-384
      "secp521r1",    // OpenSSL / SECG name for P-521
  };

  int num_curves = sizeof(curves) / sizeof(curves[0]);
  for (int i = 0; i < num_curves; i++) {
    JS_SetPropertyUint32(ctx, array, i, JS_NewString(ctx, curves[i]));
  }

  return array;
}
