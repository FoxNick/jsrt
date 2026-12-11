#include "../../crypto/crypto_kdf.h"
#include "../../util/jsutils.h"
#include "node_crypto_internal.h"

// Free callback for ArrayBuffers wrapping malloc'd derived-key bytes. QuickJS
// invokes it on GC; without it derived_key leaked (detected by LSan).
static void js_kdf_derived_key_free(JSRuntime* rt, void* opaque, void* ptr) {
  (void)rt; (void)opaque;
  free(ptr);
}

//==============================================================================
// Scrypt OpenSSL bridge
// Static OpenSSL mode - EVP_PBE_scrypt is linked directly from libcrypto.
// Declare the prototype explicitly so we do not depend on the OpenSSL headers
// being included in this translation unit.
//==============================================================================

extern int EVP_PBE_scrypt(const char *pass, size_t passlen,
                          const unsigned char *salt, size_t saltlen,
                          uint64_t N, uint64_t r, uint64_t p, uint64_t maxmem,
                          unsigned char *key, size_t keylen);

static int jsrt_scrypt_call(const uint8_t* password, size_t password_len,
                            const uint8_t* salt, size_t salt_len,
                            uint64_t N, uint64_t r, uint64_t p, uint64_t maxmem,
                            uint8_t* key, size_t keylen) {
  return EVP_PBE_scrypt((const char*)password, password_len, salt, salt_len,
                        N, r, p, maxmem, key, keylen);
}

//==============================================================================
// Key Derivation Functions (Node.js pbkdf2, hkdf)
// Phase 6: KDF Implementation
//==============================================================================

// Helper function to parse hash algorithm name
static jsrt_crypto_algorithm_t parse_hash_algorithm(const char* hash_name) {
  if (!hash_name) {
    return JSRT_CRYPTO_ALG_UNKNOWN;
  }

  if (strcmp(hash_name, "sha1") == 0 || strcmp(hash_name, "SHA-1") == 0) {
    return JSRT_CRYPTO_ALG_SHA1;
  } else if (strcmp(hash_name, "sha256") == 0 || strcmp(hash_name, "SHA-256") == 0) {
    return JSRT_CRYPTO_ALG_SHA256;
  } else if (strcmp(hash_name, "sha384") == 0 || strcmp(hash_name, "SHA-384") == 0) {
    return JSRT_CRYPTO_ALG_SHA384;
  } else if (strcmp(hash_name, "sha512") == 0 || strcmp(hash_name, "SHA-512") == 0) {
    return JSRT_CRYPTO_ALG_SHA512;
  }

  return JSRT_CRYPTO_ALG_UNKNOWN;
}

// Helper to convert JSValue (string / Buffer / TypedArray / DataView /
// ArrayBuffer / SharedArrayBuffer) to an owned heap copy.
// Returns 1 on success (caller must free(*data)), -1 on error.
// Uses the unified jsrt_to_bytes() extractor: it applies byteOffset correctly
// (the old ad-hoc probe ignored it for typed arrays) and never leaves a
// residual TypeError in ctx on wrong-typed input.
static int get_buffer_data(JSContext* ctx, JSValueConst val, uint8_t** data, size_t* len) {
  jsrt_bytes_t bytes;
  if (jsrt_to_bytes(ctx, &bytes, val) != 0 || bytes.start == NULL) {
    *data = NULL;
    *len = 0;
    return -1;
  }
  *len = bytes.length;
  *data = malloc(bytes.length ? bytes.length : 1);
  if (*data == NULL) {
    jsrt_bytes_free(ctx, &bytes);
    return -1;
  }
  if (bytes.length > 0) {
    memcpy(*data, bytes.start, bytes.length);
  }
  jsrt_bytes_free(ctx, &bytes);
  return 1;  // Indicates allocated memory
}

//==============================================================================
// PBKDF2 Implementation
//==============================================================================

// crypto.pbkdf2Sync(password, salt, iterations, keylen, digest)
JSValue js_crypto_pbkdf2_sync(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 5) {
    return JS_ThrowTypeError(ctx, "pbkdf2Sync requires 5 arguments: password, salt, iterations, keylen, digest");
  }

  // Get password
  uint8_t* password = NULL;
  size_t password_len = 0;
  int password_allocated = get_buffer_data(ctx, argv[0], &password, &password_len);
  if (password_allocated < 0) {
    return JS_ThrowTypeError(ctx, "password must be a string or Buffer");
  }

  // Get salt
  uint8_t* salt = NULL;
  size_t salt_len = 0;
  int salt_allocated = get_buffer_data(ctx, argv[1], &salt, &salt_len);
  if (salt_allocated < 0) {
    if (password_allocated > 0)
      free(password);
    return JS_ThrowTypeError(ctx, "salt must be a string or Buffer");
  }

  // Get iterations
  int32_t iterations;
  if (JS_ToInt32(ctx, &iterations, argv[2]) < 0 || iterations <= 0) {
    if (password_allocated > 0)
      free(password);
    if (salt_allocated > 0)
      free(salt);
    return JS_ThrowTypeError(ctx, "iterations must be a positive number");
  }

  // Get keylen
  int32_t keylen;
  if (JS_ToInt32(ctx, &keylen, argv[3]) < 0 || keylen <= 0) {
    if (password_allocated > 0)
      free(password);
    if (salt_allocated > 0)
      free(salt);
    return JS_ThrowTypeError(ctx, "keylen must be a positive number");
  }

  // Get digest algorithm
  const char* digest_name = JS_ToCString(ctx, argv[4]);
  if (!digest_name) {
    if (password_allocated > 0)
      free(password);
    if (salt_allocated > 0)
      free(salt);
    return JS_EXCEPTION;
  }

  jsrt_crypto_algorithm_t hash_alg = parse_hash_algorithm(digest_name);
  JS_FreeCString(ctx, digest_name);

  if (hash_alg == JSRT_CRYPTO_ALG_UNKNOWN) {
    if (password_allocated > 0)
      free(password);
    if (salt_allocated > 0)
      free(salt);
    return JS_ThrowTypeError(ctx, "Unsupported digest algorithm");
  }

  // Setup PBKDF2 parameters
  jsrt_pbkdf2_params_t params;
  params.hash_algorithm = hash_alg;
  params.salt = salt;
  params.salt_length = salt_len;
  params.iterations = iterations;

  // Derive key
  uint8_t* derived_key = NULL;
  int result = jsrt_crypto_pbkdf2_derive_key(&params, password, password_len, keylen, &derived_key);

  // Clean up input data
  if (password_allocated > 0)
    free(password);
  if (salt_allocated > 0)
    free(salt);

  if (result != 0 || !derived_key) {
    if (derived_key)
      free(derived_key);
    return JS_ThrowInternalError(ctx, "PBKDF2 key derivation failed");
  }

  // Create Uint8Array result
  JSValue array_buffer = JS_NewArrayBuffer(ctx, derived_key, keylen, js_kdf_derived_key_free, NULL, false);
  if (JS_IsException(array_buffer)) {
    free(derived_key);
    return array_buffer;
  }

  JSValue global = JS_GetGlobalObject(ctx);
  JSValue uint8_array_ctor = JS_GetPropertyStr(ctx, global, "Uint8Array");
  JSValue result_array = JS_CallConstructor(ctx, uint8_array_ctor, 1, &array_buffer);

  JS_FreeValue(ctx, uint8_array_ctor);
  JS_FreeValue(ctx, global);
  JS_FreeValue(ctx, array_buffer);

  return result_array;
}

// crypto.pbkdf2(password, salt, iterations, keylen, digest, callback)
JSValue js_crypto_pbkdf2(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 6) {
    return JS_ThrowTypeError(ctx, "pbkdf2 requires 6 arguments: password, salt, iterations, keylen, digest, callback");
  }

  if (!JS_IsFunction(ctx, argv[5])) {
    return JS_ThrowTypeError(ctx, "callback must be a function");
  }

  // Call sync version
  JSValue result = js_crypto_pbkdf2_sync(ctx, this_val, 5, argv);

  // Invoke callback asynchronously using setTimeout trick
  JSValue callback = JS_DupValue(ctx, argv[5]);

  if (JS_IsException(result)) {
    // Error case - call callback with the real Error object.
    // When JS_IsException(result) is true, `result` is the JS_EXCEPTION
    // sentinel value, NOT the actual thrown error. Use JS_GetException()
    // to retrieve the real Error object that was thrown by the sync version.
    JSValue error = JS_GetException(ctx);
    JS_FreeValue(ctx, result);  // release the JS_EXCEPTION sentinel

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue set_timeout = JS_GetPropertyStr(ctx, global, "setTimeout");

    if (JS_IsFunction(ctx, set_timeout)) {
      // Create wrapper function that calls callback(error)
      const char* wrapper_code = "(callback, error) => callback(error)";
      JSValue wrapper = jsrt_cached_fn(ctx, "kdf_cb_err", wrapper_code, strlen(wrapper_code), "<pbkdf2>");

      if (JS_IsFunction(ctx, wrapper)) {
        JSValue bound_args[] = {callback, error};
        JSValue bound = JS_Call(ctx, wrapper, JS_UNDEFINED, 2, bound_args);

        JSValue timeout_args[] = {bound, JS_NewInt32(ctx, 0)};
        JS_Call(ctx, set_timeout, JS_UNDEFINED, 2, timeout_args);

        JS_FreeValue(ctx, bound);
        JS_FreeValue(ctx, timeout_args[1]);
      }
      JS_FreeValue(ctx, wrapper);
    }

    JS_FreeValue(ctx, set_timeout);
    JS_FreeValue(ctx, global);
    JS_FreeValue(ctx, callback);
    JS_FreeValue(ctx, error);  // release the real Error object
    return JS_UNDEFINED;
  }

  // Success case - call callback(null, result)
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue set_timeout = JS_GetPropertyStr(ctx, global, "setTimeout");

  if (JS_IsFunction(ctx, set_timeout)) {
    // Create wrapper function that calls callback(null, result)
    const char* wrapper_code = "(callback, result) => callback(null, result)";
    JSValue wrapper = jsrt_cached_fn(ctx, "kdf_cb_ok", wrapper_code, strlen(wrapper_code), "<pbkdf2>");

    if (JS_IsFunction(ctx, wrapper)) {
      JSValue bound_args[] = {callback, result};
      JSValue bound = JS_Call(ctx, wrapper, JS_UNDEFINED, 2, bound_args);

      JSValue timeout_args[] = {bound, JS_NewInt32(ctx, 0)};
      JS_Call(ctx, set_timeout, JS_UNDEFINED, 2, timeout_args);

      JS_FreeValue(ctx, bound);
      JS_FreeValue(ctx, timeout_args[1]);
    }
    JS_FreeValue(ctx, wrapper);
  }

  JS_FreeValue(ctx, set_timeout);
  JS_FreeValue(ctx, global);
  JS_FreeValue(ctx, callback);
  JS_FreeValue(ctx, result);

  return JS_UNDEFINED;
}

//==============================================================================
// HKDF Implementation
//==============================================================================

// crypto.hkdfSync(digest, ikm, salt, info, keylen)
JSValue js_crypto_hkdf_sync(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 5) {
    return JS_ThrowTypeError(ctx, "hkdfSync requires 5 arguments: digest, ikm, salt, info, keylen");
  }

  // Get digest algorithm
  const char* digest_name = JS_ToCString(ctx, argv[0]);
  if (!digest_name) {
    return JS_EXCEPTION;
  }

  jsrt_crypto_algorithm_t hash_alg = parse_hash_algorithm(digest_name);
  JS_FreeCString(ctx, digest_name);

  if (hash_alg == JSRT_CRYPTO_ALG_UNKNOWN) {
    return JS_ThrowTypeError(ctx, "Unsupported digest algorithm");
  }

  // Get ikm (input key material)
  uint8_t* ikm = NULL;
  size_t ikm_len = 0;
  int ikm_allocated = get_buffer_data(ctx, argv[1], &ikm, &ikm_len);
  if (ikm_allocated < 0) {
    return JS_ThrowTypeError(ctx, "ikm must be a string or Buffer");
  }

  // Get salt
  uint8_t* salt = NULL;
  size_t salt_len = 0;
  int salt_allocated = get_buffer_data(ctx, argv[2], &salt, &salt_len);
  if (salt_allocated < 0) {
    if (ikm_allocated > 0)
      free(ikm);
    return JS_ThrowTypeError(ctx, "salt must be a string or Buffer");
  }

  // Get info
  uint8_t* info = NULL;
  size_t info_len = 0;
  int info_allocated = get_buffer_data(ctx, argv[3], &info, &info_len);
  if (info_allocated < 0) {
    if (ikm_allocated > 0)
      free(ikm);
    if (salt_allocated > 0)
      free(salt);
    return JS_ThrowTypeError(ctx, "info must be a string or Buffer");
  }

  // Get keylen
  int32_t keylen;
  if (JS_ToInt32(ctx, &keylen, argv[4]) < 0 || keylen <= 0) {
    if (ikm_allocated > 0)
      free(ikm);
    if (salt_allocated > 0)
      free(salt);
    if (info_allocated > 0)
      free(info);
    return JS_ThrowTypeError(ctx, "keylen must be a positive number");
  }

  // Setup HKDF parameters
  jsrt_hkdf_params_t params;
  params.hash_algorithm = hash_alg;
  params.salt = salt;
  params.salt_length = salt_len;
  params.info = info;
  params.info_length = info_len;

  // Derive key
  uint8_t* derived_key = NULL;
  int result = jsrt_crypto_hkdf_derive_key(&params, ikm, ikm_len, keylen, &derived_key);

  // Clean up input data
  if (ikm_allocated > 0)
    free(ikm);
  if (salt_allocated > 0)
    free(salt);
  if (info_allocated > 0)
    free(info);

  if (result != 0 || !derived_key) {
    if (derived_key)
      free(derived_key);
    return JS_ThrowInternalError(ctx, "HKDF key derivation failed");
  }

  // Create Uint8Array result
  JSValue array_buffer = JS_NewArrayBuffer(ctx, derived_key, keylen, js_kdf_derived_key_free, NULL, false);
  if (JS_IsException(array_buffer)) {
    free(derived_key);
    return array_buffer;
  }

  JSValue global = JS_GetGlobalObject(ctx);
  JSValue uint8_array_ctor = JS_GetPropertyStr(ctx, global, "Uint8Array");
  JSValue result_array = JS_CallConstructor(ctx, uint8_array_ctor, 1, &array_buffer);

  JS_FreeValue(ctx, uint8_array_ctor);
  JS_FreeValue(ctx, global);
  JS_FreeValue(ctx, array_buffer);

  return result_array;
}

// crypto.hkdf(digest, ikm, salt, info, keylen, callback)
JSValue js_crypto_hkdf(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 6) {
    return JS_ThrowTypeError(ctx, "hkdf requires 6 arguments: digest, ikm, salt, info, keylen, callback");
  }

  if (!JS_IsFunction(ctx, argv[5])) {
    return JS_ThrowTypeError(ctx, "callback must be a function");
  }

  // Call sync version
  JSValue result = js_crypto_hkdf_sync(ctx, this_val, 5, argv);

  // Invoke callback asynchronously using setTimeout trick
  JSValue callback = JS_DupValue(ctx, argv[5]);

  if (JS_IsException(result)) {
    // Error case - call callback with the real Error object.
    // When JS_IsException(result) is true, `result` is the JS_EXCEPTION
    // sentinel value, NOT the actual thrown error. Use JS_GetException()
    // to retrieve the real Error object that was thrown by the sync version.
    JSValue error = JS_GetException(ctx);
    JS_FreeValue(ctx, result);  // release the JS_EXCEPTION sentinel

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue set_timeout = JS_GetPropertyStr(ctx, global, "setTimeout");

    if (JS_IsFunction(ctx, set_timeout)) {
      // Create wrapper function that calls callback(error)
      const char* wrapper_code = "(callback, error) => callback(error)";
      JSValue wrapper = jsrt_cached_fn(ctx, "kdf_cb_err", wrapper_code, strlen(wrapper_code), "<hkdf>");

      if (JS_IsFunction(ctx, wrapper)) {
        JSValue bound_args[] = {callback, error};
        JSValue bound = JS_Call(ctx, wrapper, JS_UNDEFINED, 2, bound_args);

        JSValue timeout_args[] = {bound, JS_NewInt32(ctx, 0)};
        JS_Call(ctx, set_timeout, JS_UNDEFINED, 2, timeout_args);

        JS_FreeValue(ctx, bound);
        JS_FreeValue(ctx, timeout_args[1]);
      }
      JS_FreeValue(ctx, wrapper);
    }

    JS_FreeValue(ctx, set_timeout);
    JS_FreeValue(ctx, global);
    JS_FreeValue(ctx, callback);
    JS_FreeValue(ctx, error);  // release the real Error object
    return JS_UNDEFINED;
  }

  // Success case - call callback(null, result)
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue set_timeout = JS_GetPropertyStr(ctx, global, "setTimeout");

  if (JS_IsFunction(ctx, set_timeout)) {
    // Create wrapper function that calls callback(null, result)
    const char* wrapper_code = "(callback, result) => callback(null, result)";
    JSValue wrapper = jsrt_cached_fn(ctx, "kdf_cb_ok", wrapper_code, strlen(wrapper_code), "<hkdf>");

    if (JS_IsFunction(ctx, wrapper)) {
      JSValue bound_args[] = {callback, result};
      JSValue bound = JS_Call(ctx, wrapper, JS_UNDEFINED, 2, bound_args);

      JSValue timeout_args[] = {bound, JS_NewInt32(ctx, 0)};
      JS_Call(ctx, set_timeout, JS_UNDEFINED, 2, timeout_args);

      JS_FreeValue(ctx, bound);
      JS_FreeValue(ctx, timeout_args[1]);
    }
    JS_FreeValue(ctx, wrapper);
  }

  JS_FreeValue(ctx, set_timeout);
  JS_FreeValue(ctx, global);
  JS_FreeValue(ctx, callback);
  JS_FreeValue(ctx, result);

  return JS_UNDEFINED;
}

//==============================================================================
// Scrypt Implementation
//==============================================================================

// Default scrypt parameters (matching Node.js defaults)
#define JSRT_SCRYPT_DEFAULT_N 16384
#define JSRT_SCRYPT_DEFAULT_R 8
#define JSRT_SCRYPT_DEFAULT_P 1
#define JSRT_SCRYPT_DEFAULT_MAXMEM (32 * 1024 * 1024)

// Parse scrypt options object (or number treated as N).
// Always initializes the output parameters to defaults first.
static void parse_scrypt_options(JSContext* ctx, JSValueConst options,
                                 uint64_t* N, uint64_t* r, uint64_t* p, uint64_t* maxmem) {
  // Defaults
  *N = JSRT_SCRYPT_DEFAULT_N;
  *r = JSRT_SCRYPT_DEFAULT_R;
  *p = JSRT_SCRYPT_DEFAULT_P;
  *maxmem = JSRT_SCRYPT_DEFAULT_MAXMEM;

  if (JS_IsUndefined(options) || JS_IsNull(options)) {
    return;
  }

  // If options is a number, treat it as N (CPU/memory cost)
  if (JS_IsNumber(options)) {
    int64_t n_val = 0;
    if (JS_ToInt64(ctx, &n_val, options) == 0 && n_val > 1) {
      *N = (uint64_t)n_val;
    }
    return;
  }

  if (!JS_IsObject(options)) {
    return;
  }

  JSValue n_val = JS_GetPropertyStr(ctx, options, "N");
  if (!JS_IsUndefined(n_val) && !JS_IsNull(n_val)) {
    int64_t v = 0;
    if (JS_ToInt64(ctx, &v, n_val) == 0 && v > 1) {
      *N = (uint64_t)v;
    }
  }
  JS_FreeValue(ctx, n_val);

  JSValue r_val = JS_GetPropertyStr(ctx, options, "r");
  if (!JS_IsUndefined(r_val) && !JS_IsNull(r_val)) {
    int64_t v = 0;
    if (JS_ToInt64(ctx, &v, r_val) == 0 && v > 0) {
      *r = (uint64_t)v;
    }
  }
  JS_FreeValue(ctx, r_val);

  JSValue p_val = JS_GetPropertyStr(ctx, options, "p");
  if (!JS_IsUndefined(p_val) && !JS_IsNull(p_val)) {
    int64_t v = 0;
    if (JS_ToInt64(ctx, &v, p_val) == 0 && v > 0) {
      *p = (uint64_t)v;
    }
  }
  JS_FreeValue(ctx, p_val);

  JSValue maxmem_val = JS_GetPropertyStr(ctx, options, "maxmem");
  if (!JS_IsUndefined(maxmem_val) && !JS_IsNull(maxmem_val)) {
    int64_t v = 0;
    if (JS_ToInt64(ctx, &v, maxmem_val) == 0 && v > 0) {
      *maxmem = (uint64_t)v;
    }
  }
  JS_FreeValue(ctx, maxmem_val);
}

// crypto.scryptSync(password, salt, keylen[, options])
JSValue js_crypto_scrypt_sync(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 3) {
    return JS_ThrowTypeError(ctx, "scryptSync requires at least 3 arguments: password, salt, keylen");
  }

  // Get password
  uint8_t* password = NULL;
  size_t password_len = 0;
  int password_allocated = get_buffer_data(ctx, argv[0], &password, &password_len);
  if (password_allocated < 0) {
    return JS_ThrowTypeError(ctx, "password must be a string or Buffer");
  }

  // Get salt
  uint8_t* salt = NULL;
  size_t salt_len = 0;
  int salt_allocated = get_buffer_data(ctx, argv[1], &salt, &salt_len);
  if (salt_allocated < 0) {
    if (password_allocated > 0)
      free(password);
    return JS_ThrowTypeError(ctx, "salt must be a string or Buffer");
  }

  // Get keylen
  int32_t keylen;
  if (JS_ToInt32(ctx, &keylen, argv[2]) < 0 || keylen <= 0) {
    if (password_allocated > 0)
      free(password);
    if (salt_allocated > 0)
      free(salt);
    return JS_ThrowTypeError(ctx, "keylen must be a positive number");
  }

  // Parse options (4th argument, optional)
  uint64_t N, r, p, maxmem;
  if (argc > 3) {
    parse_scrypt_options(ctx, argv[3], &N, &r, &p, &maxmem);
  } else {
    N = JSRT_SCRYPT_DEFAULT_N;
    r = JSRT_SCRYPT_DEFAULT_R;
    p = JSRT_SCRYPT_DEFAULT_P;
    maxmem = JSRT_SCRYPT_DEFAULT_MAXMEM;
  }

  // Allocate output buffer
  uint8_t* derived_key = malloc(keylen);
  if (!derived_key) {
    if (password_allocated > 0)
      free(password);
    if (salt_allocated > 0)
      free(salt);
    return JS_ThrowOutOfMemory(ctx);
  }

  // Derive key using EVP_PBE_scrypt (returns 1 on success, 0 on failure)
  int result = jsrt_scrypt_call(password, password_len, salt, salt_len, N, r, p, maxmem,
                                derived_key, (size_t)keylen);

  // Clean up input data
  if (password_allocated > 0)
    free(password);
  if (salt_allocated > 0)
    free(salt);

  if (result != 1) {
    free(derived_key);
    return JS_ThrowInternalError(ctx, "scrypt key derivation failed");
  }

  // Create Uint8Array result
  JSValue array_buffer = JS_NewArrayBuffer(ctx, derived_key, keylen, js_kdf_derived_key_free, NULL, false);
  if (JS_IsException(array_buffer)) {
    free(derived_key);
    return array_buffer;
  }

  JSValue global = JS_GetGlobalObject(ctx);
  JSValue uint8_array_ctor = JS_GetPropertyStr(ctx, global, "Uint8Array");
  JSValue result_array = JS_CallConstructor(ctx, uint8_array_ctor, 1, &array_buffer);

  JS_FreeValue(ctx, uint8_array_ctor);
  JS_FreeValue(ctx, global);
  JS_FreeValue(ctx, array_buffer);

  return result_array;
}

// crypto.scrypt(password, salt, keylen[, options], callback)
JSValue js_crypto_scrypt(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 4) {
    return JS_ThrowTypeError(ctx, "scrypt requires at least 4 arguments: password, salt, keylen, callback");
  }

  if (!JS_IsFunction(ctx, argv[argc - 1])) {
    return JS_ThrowTypeError(ctx, "callback must be a function");
  }

  // Call sync version with all arguments except the callback
  int sync_argc = argc - 1;
  JSValue result = js_crypto_scrypt_sync(ctx, this_val, sync_argc, argv);

  // Invoke callback asynchronously using setTimeout trick (same as pbkdf2/hkdf)
  JSValue callback = JS_DupValue(ctx, argv[argc - 1]);

  if (JS_IsException(result)) {
    // Error case - call callback with the real Error object.
    // When JS_IsException(result) is true, `result` is the JS_EXCEPTION
    // sentinel value, NOT the actual thrown error. Use JS_GetException()
    // to retrieve the real Error object that was thrown by the sync version.
    JSValue error = JS_GetException(ctx);
    JS_FreeValue(ctx, result);  // release the JS_EXCEPTION sentinel

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue set_timeout = JS_GetPropertyStr(ctx, global, "setTimeout");

    if (JS_IsFunction(ctx, set_timeout)) {
      // Create wrapper function that calls callback(error)
      const char* wrapper_code = "(callback, error) => callback(error)";
      JSValue wrapper = jsrt_cached_fn(ctx, "kdf_cb_err", wrapper_code, strlen(wrapper_code), "<scrypt>");

      if (JS_IsFunction(ctx, wrapper)) {
        JSValue bound_args[] = {callback, error};
        JSValue bound = JS_Call(ctx, wrapper, JS_UNDEFINED, 2, bound_args);

        JSValue timeout_args[] = {bound, JS_NewInt32(ctx, 0)};
        JS_Call(ctx, set_timeout, JS_UNDEFINED, 2, timeout_args);

        JS_FreeValue(ctx, bound);
        JS_FreeValue(ctx, timeout_args[1]);
      }
      JS_FreeValue(ctx, wrapper);
    }

    JS_FreeValue(ctx, set_timeout);
    JS_FreeValue(ctx, global);
    JS_FreeValue(ctx, callback);
    JS_FreeValue(ctx, error);  // release the real Error object
    return JS_UNDEFINED;
  }

  // Success case - call callback(null, result)
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue set_timeout = JS_GetPropertyStr(ctx, global, "setTimeout");

  if (JS_IsFunction(ctx, set_timeout)) {
    // Create wrapper function that calls callback(null, result)
    const char* wrapper_code = "(callback, result) => callback(null, result)";
    JSValue wrapper = jsrt_cached_fn(ctx, "kdf_cb_ok", wrapper_code, strlen(wrapper_code), "<scrypt>");

    if (JS_IsFunction(ctx, wrapper)) {
      JSValue bound_args[] = {callback, result};
      JSValue bound = JS_Call(ctx, wrapper, JS_UNDEFINED, 2, bound_args);

      JSValue timeout_args[] = {bound, JS_NewInt32(ctx, 0)};
      JS_Call(ctx, set_timeout, JS_UNDEFINED, 2, timeout_args);

      JS_FreeValue(ctx, bound);
      JS_FreeValue(ctx, timeout_args[1]);
    }
    JS_FreeValue(ctx, wrapper);
  }

  JS_FreeValue(ctx, set_timeout);
  JS_FreeValue(ctx, global);
  JS_FreeValue(ctx, callback);
  JS_FreeValue(ctx, result);

  return JS_UNDEFINED;
}
