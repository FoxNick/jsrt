#include "../../crypto/crypto_subtle.h"
#include <openssl/rand.h>
#include "../../util/jsutils.h"
#include "../node_modules.h"
#include "node_crypto_internal.h"

// Forward declarations for helpers defined later in this file.
static JSValue jsrt_subtle_promise_get_sync(JSContext* ctx, JSValue promise);

//==============================================================================
// KeyObject Class Implementation
// Wraps WebCrypto CryptoKey with Node.js-compatible API
//==============================================================================

// KeyObject opaque structure (wraps CryptoKey)
typedef struct {
  JSContext* ctx;
  JSValue crypto_key;  // WebCrypto CryptoKey object
} JSNodeKeyObject;

static __thread JSClassID js_node_keyobject_class_id;

// KeyObject finalizer
static void js_node_keyobject_finalizer(JSRuntime* rt, JSValue val) {
  JSNodeKeyObject* keyobj = JS_GetOpaque(val, js_node_keyobject_class_id);
  if (keyobj) {
    if (!JS_IsUndefined(keyobj->crypto_key)) {
      JS_FreeValueRT(rt, keyobj->crypto_key);
    }
    js_free_rt(rt, keyobj);
  }
}

static JSClassDef js_node_keyobject_class = {
    .class_name = "KeyObject",
    .finalizer = js_node_keyobject_finalizer,
};

// Initialize KeyObject class
void js_node_keyobject_init_class(JSRuntime* rt) {
  JS_NewClassID(&js_node_keyobject_class_id);
  JS_NewClass(rt, js_node_keyobject_class_id, &js_node_keyobject_class);
}

//==============================================================================
// KeyObject Getters
//==============================================================================

// keyObject.type getter
static JSValue js_keyobject_get_type(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSNodeKeyObject* keyobj = JS_GetOpaque(this_val, js_node_keyobject_class_id);
  if (!keyobj) {
    return JS_ThrowTypeError(ctx, "Invalid KeyObject");
  }

  JSValue type = JS_GetPropertyStr(ctx, keyobj->crypto_key, "type");
  return type;
}

// keyObject.asymmetricKeyType getter
static JSValue js_keyobject_get_asymmetric_key_type(JSContext* ctx, JSValueConst this_val, int argc,
                                                    JSValueConst* argv) {
  JSNodeKeyObject* keyobj = JS_GetOpaque(this_val, js_node_keyobject_class_id);
  if (!keyobj) {
    return JS_ThrowTypeError(ctx, "Invalid KeyObject");
  }

  // Check if it's a secret key first
  JSValue type_val = JS_GetPropertyStr(ctx, keyobj->crypto_key, "type");
  const char* type = JS_ToCString(ctx, type_val);
  JS_FreeValue(ctx, type_val);

  if (strcmp(type, "secret") == 0) {
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
  }
  JS_FreeCString(ctx, type);

  // Get algorithm name from CryptoKey
  JSValue alg_val = JS_GetPropertyStr(ctx, keyobj->crypto_key, "algorithm");
  JSValue name_val = JS_GetPropertyStr(ctx, alg_val, "name");
  const char* alg_name = JS_ToCString(ctx, name_val);
  JS_FreeValue(ctx, name_val);
  JS_FreeValue(ctx, alg_val);

  // Map WebCrypto algorithm names to Node.js asymmetric key types
  JSValue result = JS_UNDEFINED;
  if (strstr(alg_name, "RSA") != NULL) {
    result = JS_NewString(ctx, "rsa");
  } else if (strcmp(alg_name, "ECDSA") == 0 || strcmp(alg_name, "ECDH") == 0) {
    result = JS_NewString(ctx, "ec");
  }

  JS_FreeCString(ctx, alg_name);
  return result;
}

// keyObject.asymmetricKeyDetails getter
static JSValue js_keyobject_get_asymmetric_key_details(JSContext* ctx, JSValueConst this_val, int argc,
                                                       JSValueConst* argv) {
  JSNodeKeyObject* keyobj = JS_GetOpaque(this_val, js_node_keyobject_class_id);
  if (!keyobj) {
    return JS_ThrowTypeError(ctx, "Invalid KeyObject");
  }

  // Check if it's a secret key first
  JSValue type_val = JS_GetPropertyStr(ctx, keyobj->crypto_key, "type");
  const char* type = JS_ToCString(ctx, type_val);
  JS_FreeValue(ctx, type_val);

  if (strcmp(type, "secret") == 0) {
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
  }
  JS_FreeCString(ctx, type);

  // Get algorithm details from CryptoKey
  JSValue alg_val = JS_GetPropertyStr(ctx, keyobj->crypto_key, "algorithm");
  JSValue name_val = JS_GetPropertyStr(ctx, alg_val, "name");
  const char* alg_name = JS_ToCString(ctx, name_val);
  JS_FreeValue(ctx, name_val);

  JSValue details = JS_NewObject(ctx);

  // RSA key details
  if (strstr(alg_name, "RSA") != NULL) {
    JSValue modulus_length = JS_GetPropertyStr(ctx, alg_val, "modulusLength");
    if (JS_IsUndefined(modulus_length)) {
      JS_FreeValue(ctx, modulus_length);
      // Imported DER keys carry the modulus length on the CryptoKey itself.
      modulus_length = JS_GetPropertyStr(ctx, keyobj->crypto_key, "modulusLength");
    }
    JSValue public_exponent = JS_GetPropertyStr(ctx, alg_val, "publicExponent");

    if (!JS_IsUndefined(modulus_length)) {
      JS_SetPropertyStr(ctx, details, "modulusLength", JS_DupValue(ctx, modulus_length));
    }
    if (!JS_IsUndefined(public_exponent)) {
      // Convert Uint8Array to BigInt for publicExponent
      JS_SetPropertyStr(ctx, details, "publicExponent", JS_DupValue(ctx, public_exponent));
    }

    JS_FreeValue(ctx, modulus_length);
    JS_FreeValue(ctx, public_exponent);
  }
  // EC key details
  else if (strcmp(alg_name, "ECDSA") == 0 || strcmp(alg_name, "ECDH") == 0) {
    JSValue named_curve = JS_GetPropertyStr(ctx, alg_val, "namedCurve");
    if (!JS_IsUndefined(named_curve)) {
      JS_SetPropertyStr(ctx, details, "namedCurve", JS_DupValue(ctx, named_curve));
    }
    JS_FreeValue(ctx, named_curve);
  }

  JS_FreeCString(ctx, alg_name);
  JS_FreeValue(ctx, alg_val);
  return details;
}

// keyObject.symmetricKeySize getter
static JSValue js_keyobject_get_symmetric_key_size(JSContext* ctx, JSValueConst this_val, int argc,
                                                   JSValueConst* argv) {
  JSNodeKeyObject* keyobj = JS_GetOpaque(this_val, js_node_keyobject_class_id);
  if (!keyobj) {
    return JS_ThrowTypeError(ctx, "Invalid KeyObject");
  }

  // Check if it's a secret key
  JSValue type_val = JS_GetPropertyStr(ctx, keyobj->crypto_key, "type");
  const char* type = JS_ToCString(ctx, type_val);
  JS_FreeValue(ctx, type_val);

  if (strcmp(type, "secret") != 0) {
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
  }
  JS_FreeCString(ctx, type);

  // Get key data size
  JSValue key_data = JS_GetPropertyStr(ctx, keyobj->crypto_key, "__keyData");
  if (JS_IsUndefined(key_data)) {
    JS_FreeValue(ctx, key_data);
    return JS_UNDEFINED;
  }

  size_t key_size;
  uint8_t* key_bytes = JS_GetArrayBuffer(ctx, &key_size, key_data);
  JS_FreeValue(ctx, key_data);

  if (!key_bytes) {
    return JS_UNDEFINED;
  }

  return JS_NewInt32(ctx, (int32_t)key_size);
}

//==============================================================================
// keyObject.export(options) - Export key in various formats
//==============================================================================

// Convert DER bytes to a PEM string (base64 body wrapped at 64 chars).
static JSValue jsrt_node_der_to_pem(JSContext* ctx, const uint8_t* der, size_t len, const char* label) {
  char* b64 = node_crypto_base64_encode(der, len);
  if (!b64) return JS_ThrowOutOfMemory(ctx);
  size_t b64len = strlen(b64);
  size_t header_len = strlen(label) + 16;   // "-----BEGIN " + label + "-----\n"
  size_t footer_len = strlen(label) + 14;   // "-----END " + label + "-----\n"
  size_t lines = (b64len + 63) / 64;
  size_t total = header_len + b64len + lines + footer_len + 1;
  char* out = (char*)malloc(total);
  if (!out) {
    free(b64);
    return JS_ThrowOutOfMemory(ctx);
  }
  size_t o = 0;
  o += (size_t)snprintf(out + o, total - o, "-----BEGIN %s-----\n", label);
  for (size_t i = 0; i < b64len; i += 64) {
    size_t chunk = b64len - i < 64 ? b64len - i : 64;
    memcpy(out + o, b64 + i, chunk);
    o += chunk;
    out[o++] = '\n';
  }
  o += (size_t)snprintf(out + o, total - o, "-----END %s-----\n", label);
  free(b64);
  JSValue str = JS_NewStringLen(ctx, out, o);
  free(out);
  return str;
}

static JSValue js_keyobject_export(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSNodeKeyObject* keyobj = JS_GetOpaque(this_val, js_node_keyobject_class_id);
  if (!keyobj) {
    return JS_ThrowTypeError(ctx, "Invalid KeyObject");
  }

  // Default options
  const char* format = "pem";
  const char* type = NULL;
  bool owns_format = false;
  bool owns_type = false;

  // Parse options object if provided
  if (argc > 0 && JS_IsObject(argv[0])) {
    JSValue format_val = JS_GetPropertyStr(ctx, argv[0], "format");
    if (!JS_IsUndefined(format_val)) {
      format = JS_ToCString(ctx, format_val);
      owns_format = true;
    }
    JS_FreeValue(ctx, format_val);

    JSValue type_val = JS_GetPropertyStr(ctx, argv[0], "type");
    if (!JS_IsUndefined(type_val)) {
      type = JS_ToCString(ctx, type_val);
      owns_type = true;
    }
    JS_FreeValue(ctx, type_val);
  }

  // Get key type
  JSValue key_type_val = JS_GetPropertyStr(ctx, keyobj->crypto_key, "type");
  const char* key_type = JS_ToCString(ctx, key_type_val);
  JS_FreeValue(ctx, key_type_val);

  JSValue result = JS_UNDEFINED;

  // Map the Node.js `type` option to a WebCrypto export format.
  const char* webcrypto_format = NULL;
  if (type && strcmp(type, "pkcs1") == 0) {
    webcrypto_format = "pkcs1";
  } else if (type && strcmp(type, "pkcs8") == 0) {
    webcrypto_format = "pkcs8";
  } else if (type && strcmp(type, "spki") == 0) {
    webcrypto_format = "spki";
  } else if (strcmp(key_type, "public") == 0) {
    webcrypto_format = "spki";
  } else if (strcmp(key_type, "private") == 0) {
    webcrypto_format = "pkcs8";
  } else if (strcmp(key_type, "secret") == 0) {
    webcrypto_format = "raw";
  }

  if (strcmp(format, "pem") == 0 && strcmp(key_type, "secret") == 0) {
    JS_FreeCString(ctx, key_type);
    if (owns_format) JS_FreeCString(ctx, format);
    if (owns_type) JS_FreeCString(ctx, type);
    return JS_ThrowTypeError(ctx, "Secret keys cannot be exported in PEM format");
  }

  if (!webcrypto_format) {
    result = JS_ThrowTypeError(ctx, "Unsupported export format");
  } else {
    // Call WebCrypto exportKey and unwrap the already-resolved Promise so that
    // Node.js KeyObject.export() returns synchronously.
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue crypto = JS_GetPropertyStr(ctx, global, "crypto");
    JSValue subtle = JS_GetPropertyStr(ctx, crypto, "subtle");
    JSValue export_key = JS_GetPropertyStr(ctx, subtle, "exportKey");

    JSValue args[2];
    args[0] = JS_NewString(ctx, webcrypto_format);
    args[1] = JS_DupValue(ctx, keyobj->crypto_key);

    JSValue promise = JS_Call(ctx, export_key, subtle, 2, args);
    JS_FreeValue(ctx, args[0]);
    JS_FreeValue(ctx, args[1]);
    JS_FreeValue(ctx, export_key);
    JS_FreeValue(ctx, subtle);
    JS_FreeValue(ctx, crypto);
    JS_FreeValue(ctx, global);

    result = jsrt_subtle_promise_get_sync(ctx, promise);
    if (!JS_IsException(result) && strcmp(format, "der") == 0) {
      // Node.js returns a Buffer (not a raw ArrayBuffer) for DER exports.
      size_t der_len = 0;
      uint8_t* der = JS_GetArrayBuffer(ctx, &der_len, result);
      if (der) {
        JSValue ab = JS_NewArrayBufferCopy(ctx, der, der_len);
        JS_FreeValue(ctx, result);
        if (JS_IsException(ab)) {
          result = ab;
        } else {
          JSValue global = JS_GetGlobalObject(ctx);
          JSValue buffer_ctor = JS_GetPropertyStr(ctx, global, "Buffer");
          JSValue from_fn = JS_GetPropertyStr(ctx, buffer_ctor, "from");
          if (JS_IsFunction(ctx, from_fn)) {
            JSValue buf_args[1] = { ab };
            result = JS_Call(ctx, from_fn, buffer_ctor, 1, buf_args);
            JS_FreeValue(ctx, ab);
          } else {
            result = ab;
          }
          JS_FreeValue(ctx, from_fn);
          JS_FreeValue(ctx, buffer_ctor);
          JS_FreeValue(ctx, global);
        }
      }
    } else if (!JS_IsException(result) && strcmp(format, "pem") == 0) {
      size_t der_len = 0;
      uint8_t* der = JS_GetArrayBuffer(ctx, &der_len, result);
      if (der) {
        const char* label = strcmp(webcrypto_format, "pkcs1") == 0
                                ? (strcmp(key_type, "public") == 0 ? "RSA PUBLIC KEY" : "RSA PRIVATE KEY")
                                : (strcmp(webcrypto_format, "spki") == 0 ? "PUBLIC KEY" : "PRIVATE KEY");
        JSValue pem = jsrt_node_der_to_pem(ctx, der, der_len, label);
        JS_FreeValue(ctx, result);
        result = pem;
      }
    }
  }

  JS_FreeCString(ctx, key_type);
  if (owns_format) JS_FreeCString(ctx, format);
  if (owns_type) JS_FreeCString(ctx, type);
  return result;
}

//==============================================================================
// Internal helper: Create KeyObject from CryptoKey (JSCFunction wrapper)
//==============================================================================

JSValue js_node_keyobject_from_cryptokey_wrapper(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "__createKeyObjectFromCryptoKey requires 1 argument");
  }
  return js_node_keyobject_from_cryptokey(ctx, argv[0]);
}

// Internal helper: Create KeyObject from CryptoKey
JSValue js_node_keyobject_from_cryptokey(JSContext* ctx, JSValue crypto_key) {
  JSNodeKeyObject* keyobj = js_mallocz(ctx, sizeof(JSNodeKeyObject));
  if (!keyobj) {
    return JS_ThrowOutOfMemory(ctx);
  }

  keyobj->ctx = ctx;
  keyobj->crypto_key = JS_DupValue(ctx, crypto_key);

  JSValue obj = JS_NewObjectClass(ctx, js_node_keyobject_class_id);
  JS_SetOpaque(obj, keyobj);

  // Add getter properties
  JS_DefinePropertyGetSet(ctx, obj, JS_NewAtom(ctx, "type"), JS_NewCFunction(ctx, js_keyobject_get_type, "get type", 0),
                          JS_UNDEFINED, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);

  JS_DefinePropertyGetSet(ctx, obj, JS_NewAtom(ctx, "asymmetricKeyType"),
                          JS_NewCFunction(ctx, js_keyobject_get_asymmetric_key_type, "get asymmetricKeyType", 0),
                          JS_UNDEFINED, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);

  JS_DefinePropertyGetSet(ctx, obj, JS_NewAtom(ctx, "asymmetricKeyDetails"),
                          JS_NewCFunction(ctx, js_keyobject_get_asymmetric_key_details, "get asymmetricKeyDetails", 0),
                          JS_UNDEFINED, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);

  JS_DefinePropertyGetSet(ctx, obj, JS_NewAtom(ctx, "symmetricKeySize"),
                          JS_NewCFunction(ctx, js_keyobject_get_symmetric_key_size, "get symmetricKeySize", 0),
                          JS_UNDEFINED, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);

  // Add export method
  JS_SetPropertyStr(ctx, obj, "export", JS_NewCFunction(ctx, js_keyobject_export, "export", 1));

  return obj;
}

JSValue js_node_keyobject_get_cryptokey(JSContext* ctx, JSValueConst key) {
  JSNodeKeyObject* keyobj = JS_GetOpaque(key, js_node_keyobject_class_id);
  if (!keyobj || JS_IsUndefined(keyobj->crypto_key)) {
    return JS_UNDEFINED;
  }
  return JS_DupValue(ctx, keyobj->crypto_key);
}

//==============================================================================
// Internal helper: Synchronously unwrap a SubtleCrypto Promise
//==============================================================================
// The WebCrypto SubtleCrypto C helpers (jsrt_subtle_generateKey,
// jsrt_subtle_importKey, jsrt_subtle_exportKey, ...) perform their underlying
// work synchronously and then wrap the result in an already-resolved (or
// already-rejected) Promise via create_resolved_promise / create_rejected_promise.
//
// Node.js crypto APIs such as generateKeyPairSync, generateKeySync,
// createSecretKey, createPublicKey and createPrivateKey are synchronous, so
// they must NOT return a Promise. This helper unwraps the SubtleCrypto Promise
// so the caller can return the underlying value synchronously.
//
// Behavior:
//   * If `promise` is JS_EXCEPTION (e.g. Promise ctor unavailable), it is
//     returned as-is so the caller propagates the existing exception.
//   * If the Promise is fulfilled, the resolved value is returned (ownership
//     transferred to caller; the Promise wrapper is freed).
//   * If the Promise is rejected, the rejection reason is re-thrown on `ctx`
//     (JS_Throw takes ownership of the reason) and JS_EXCEPTION is returned.
//   * If the Promise is pending (should not happen for these sync ops), an
//     InternalError is thrown and JS_EXCEPTION is returned.
static JSValue jsrt_subtle_promise_get_sync(JSContext* ctx, JSValue promise) {
  if (JS_IsException(promise)) {
    // The real exception is already pending on ctx; just propagate the sentinel.
    return promise;
  }

  JSPromiseStateEnum state = JS_PromiseState(ctx, promise);

  if (state == JS_PROMISE_FULFILLED) {
    // Transfer ownership of the resolved value to the caller; drop the wrapper.
    JSValue result = JS_PromiseResult(ctx, promise);
    JS_FreeValue(ctx, promise);
    return result;
  }

  if (state == JS_PROMISE_REJECTED) {
    // Re-throw the rejection reason synchronously. JS_Throw() takes ownership
    // of `reason`, so we must NOT free it afterwards.
    JSValue reason = JS_PromiseResult(ctx, promise);
    JS_Throw(ctx, reason);
    JS_FreeValue(ctx, promise);
    return JS_EXCEPTION;
  }

  // JS_PROMISE_PENDING (or `promise` is not a Promise at all). The SubtleCrypto
  // helpers in this build complete synchronously, so this should never happen.
  JS_FreeValue(ctx, promise);
  return JS_ThrowInternalError(ctx,
      "WebCrypto SubtleCrypto operation did not complete synchronously");
}

//==============================================================================
// KeyObject Factory Functions
//==============================================================================

// createSecretKey(key, encoding)
JSValue js_crypto_create_secret_key(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "createSecretKey requires at least 1 argument");
  }

  // Parse key input via unified extractor (Buffer / TypedArray / DataView /
  // ArrayBuffer / SharedArrayBuffer) with correct byteOffset and no residual
  // exception on wrong-typed input.
  jsrt_str_t key_view;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &key_view))) {
    return JS_ThrowTypeError(ctx, "Key must be a Buffer or TypedArray");
  }
  uint8_t* key_data = (uint8_t*)key_view.start;
  size_t key_size = key_view.length;

  // Create CryptoKey using WebCrypto importKey with raw format.
  // We call the underlying C function (jsrt_subtle_importKey) directly instead
  // of going through the JS layer so we can return the KeyObject synchronously,
  // as required by Node.js createSecretKey().

  // Copy key data into an engine-owned ArrayBuffer. JS_NewArrayBufferCopy
  // allocates with the engine allocator and is freed by the engine, avoiding
  // the allocator mismatch of js_malloc + compat free() that crashed on GC.
  JSValue key_buffer = JS_NewArrayBufferCopy(ctx, key_data, key_size);
  if (JS_IsException(key_buffer)) {
    return JS_EXCEPTION;
  }

  JSValue alg = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, alg, "name", JS_NewString(ctx, "HMAC"));
  JS_SetPropertyStr(ctx, alg, "hash", JS_NewString(ctx, "SHA-256"));

  // Usages array
  JSValue usages = JS_NewArray(ctx);
  JS_SetPropertyUint32(ctx, usages, 0, JS_NewString(ctx, "sign"));
  JS_SetPropertyUint32(ctx, usages, 1, JS_NewString(ctx, "verify"));

  JSValue args[5];
  args[0] = JS_NewString(ctx, "raw");
  args[1] = key_buffer;
  args[2] = alg;
  args[3] = JS_NewBool(ctx, true);  // extractable
  args[4] = usages;

  JSValue crypto_key_promise = jsrt_subtle_importKey(ctx, JS_UNDEFINED, 5, args);

  JS_FreeValue(ctx, args[0]);
  JS_FreeValue(ctx, args[1]);
  JS_FreeValue(ctx, args[2]);
  JS_FreeValue(ctx, args[3]);
  JS_FreeValue(ctx, args[4]);

  // Synchronously unwrap the CryptoKey from the SubtleCrypto Promise.
  JSValue crypto_key = jsrt_subtle_promise_get_sync(ctx, crypto_key_promise);
  if (JS_IsException(crypto_key)) {
    return crypto_key;  // error already thrown on ctx
  }

  // Wrap the CryptoKey in a Node.js KeyObject and return it synchronously.
  JSValue result = js_node_keyobject_from_cryptokey(ctx, crypto_key);
  JS_FreeValue(ctx, crypto_key);

  return result;
}

// Import a Node.js key input that is PEM or DER encoded (optionally wrapped in
// a {key, format, type} options object). Returns a KeyObject.
static uint8_t* jsrt_node_b64_decode(const char* input, size_t input_len, size_t* out_len);

static JSValue jsrt_node_try_import(JSContext* ctx, const uint8_t* der, size_t len,
                                    const char* fmt, bool want_private) {
  JSValue alg = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, alg, "name", JS_NewString(ctx, "RSASSA-PKCS1-v1_5"));
  JS_SetPropertyStr(ctx, alg, "hash", JS_NewString(ctx, "SHA-256"));
  JSValue usages = JS_NewArray(ctx);
  JS_SetPropertyUint32(ctx, usages, 0, JS_NewString(ctx, want_private ? "sign" : "verify"));
  JSValue der_buffer = JS_NewArrayBufferCopy(ctx, der, len);
  if (JS_IsException(der_buffer)) {
    JS_FreeValue(ctx, alg);
    JS_FreeValue(ctx, usages);
    return JS_EXCEPTION;
  }
  JSValue args[5];
  args[0] = JS_NewString(ctx, fmt);
  args[1] = der_buffer;
  args[2] = alg;
  args[3] = JS_NewBool(ctx, true);
  args[4] = usages;
  JSValue promise = jsrt_subtle_importKey(ctx, JS_UNDEFINED, 5, args);
  JS_FreeValue(ctx, args[0]);
  JS_FreeValue(ctx, args[1]);
  JS_FreeValue(ctx, args[2]);
  JS_FreeValue(ctx, args[3]);
  JS_FreeValue(ctx, args[4]);
  JSValue ck = jsrt_subtle_promise_get_sync(ctx, promise);
  if (JS_IsException(ck)) {
    JSValue exc = JS_GetException(ctx);
    JS_FreeValue(ctx, exc);
    return JS_UNDEFINED;
  }
  return ck;
}

static JSValue jsrt_node_import_key_der_pem(JSContext* ctx, JSValueConst input, bool want_private) {
  JSValue key_val = JS_UNDEFINED;
  bool owns_key = false;
  const char* type_hint = NULL;
  bool owns_type = false;
  const char* fmt_hint = NULL;
  bool owns_fmt = false;

  if (JS_IsObject(input) && !JS_IsString(input)) {
    JSValue inner = JS_GetPropertyStr(ctx, input, "key");
    if (JS_IsUndefined(inner)) {
      JS_FreeValue(ctx, inner);
      key_val = JS_DupValue(ctx, input);
    } else {
      // Unwrap only if .key holds key material (string or typed buffer). A
      // plain options object without usable .key content is treated as-is.
      if (JS_IsString(inner)) {
        key_val = inner;
      } else {
        jsrt_str_t probe;
        if (!JS_IsException(jsrt_typed_array_data(ctx, inner, &probe))) {
          key_val = inner;
        } else {
          JS_FreeValue(ctx, inner);
          key_val = JS_DupValue(ctx, input);
        }
      }
    }
    owns_key = true;
    JSValue t = JS_GetPropertyStr(ctx, input, "type");
    if (!JS_IsUndefined(t)) {
      type_hint = JS_ToCString(ctx, t);
      owns_type = true;
    }
    JS_FreeValue(ctx, t);
    JSValue f = JS_GetPropertyStr(ctx, input, "format");
    if (!JS_IsUndefined(f)) {
      fmt_hint = JS_ToCString(ctx, f);
      owns_fmt = true;
    }
    JS_FreeValue(ctx, f);
  } else {
    key_val = JS_DupValue(ctx, input);
    owns_key = true;
  }

  uint8_t* der = NULL;
  size_t der_len = 0;
  const char* detected_type = NULL;

  if (JS_IsString(key_val)) {
    const char* s = JS_ToCString(ctx, key_val);
    if (!s) {
      if (owns_key) JS_FreeValue(ctx, key_val);
      if (owns_type) JS_FreeCString(ctx, type_hint);
      if (owns_fmt) JS_FreeCString(ctx, fmt_hint);
      return JS_ThrowTypeError(ctx, "Invalid key string");
    }
    if (strstr(s, "-----BEGIN") != NULL) {
      if (strstr(s, "RSA PRIVATE KEY") != NULL || strstr(s, "RSA PUBLIC KEY") != NULL) {
        detected_type = "pkcs1";
      } else if (strstr(s, "PRIVATE KEY") != NULL) {
        detected_type = "pkcs8";
      } else if (strstr(s, "PUBLIC KEY") != NULL) {
        detected_type = "spki";
      }
      const char* body = strchr(s, '\n');
      const char* end = strstr(s, "-----END");
      if (!body || !end || end <= body) {
        JS_FreeCString(ctx, s);
        if (owns_key) JS_FreeValue(ctx, key_val);
        if (owns_type) JS_FreeCString(ctx, type_hint);
        if (owns_fmt) JS_FreeCString(ctx, fmt_hint);
        return JS_ThrowTypeError(ctx, "Invalid PEM key");
      }
      der = jsrt_node_b64_decode(body, (size_t)(end - body), &der_len);
    }
    JS_FreeCString(ctx, s);
  } else {
    jsrt_str_t v;
    if (!JS_IsException(jsrt_typed_array_data(ctx, key_val, &v))) {
      der = (uint8_t*)malloc(v.length);
      if (der) {
        memcpy(der, v.start, v.length);
        der_len = v.length;
      }
    }
  }

  if (!der || der_len == 0) {
    free(der);
    if (owns_key) JS_FreeValue(ctx, key_val);
    if (owns_type) JS_FreeCString(ctx, type_hint);
    if (owns_fmt) JS_FreeCString(ctx, fmt_hint);
    return JS_ThrowTypeError(ctx, "Key must be a KeyObject, JWK, PEM string, or DER buffer");
  }

  const char* format = NULL;
  bool explicit_type = false;
  if (type_hint && strcmp(type_hint, "auto") != 0) {
    explicit_type = true;
    if (strcmp(type_hint, "pkcs1") == 0) format = "pkcs1";
    else if (strcmp(type_hint, "pkcs8") == 0) format = "pkcs8";
    else if (strcmp(type_hint, "spki") == 0) format = "spki";
  }
  if (!format && detected_type) format = detected_type;
  if (!format) format = want_private ? "pkcs8" : "spki";

  const char* candidates[2];
  int ncand = 0;
  candidates[ncand++] = format;
  // An explicit type must not silently fall back to another encoding.
  if (!explicit_type && (strcmp(format, "pkcs8") == 0 || strcmp(format, "spki") == 0)) {
    candidates[ncand++] = "pkcs1";
  }
  // A PEM body whose label says PKCS#1 but whose DER is a PKCS#8
  // PrivateKeyInfo is common in the field (MISLABELED_PKCS8). The
  // `type: "pkcs1"`/`"spki"` route cannot parse it and its own fallbacks
  // only try public-key forms, so probe the opposite private encoding last.
  if (!explicit_type && strcmp(format, "pkcs1") == 0 && want_private) {
    candidates[ncand++] = "pkcs8";
  }

  JSValue ck = JS_UNDEFINED;
  for (int i = 0; i < ncand; i++) {
    ck = jsrt_node_try_import(ctx, der, der_len, candidates[i], want_private);
    if (!JS_IsException(ck) && !JS_IsUndefined(ck)) break;
  }

  free(der);
  if (owns_key) JS_FreeValue(ctx, key_val);
  if (owns_type) JS_FreeCString(ctx, type_hint);
  if (owns_fmt) JS_FreeCString(ctx, fmt_hint);

  if (JS_IsException(ck) || JS_IsUndefined(ck)) {
    return JS_ThrowTypeError(ctx, want_private ? "Failed to import private key" : "Failed to import public key");
  }
  JSValue ko = js_node_keyobject_from_cryptokey(ctx, ck);
  JS_FreeValue(ctx, ck);
  return ko;
}

// createPublicKey(key)
JSValue js_crypto_create_public_key(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "createPublicKey requires at least 1 argument");
  }

  JSValue key_input = argv[0];
  JSValue raw_input = argv[0];
  // Node supports createPublicKey({key, format, type}) — unwrap .key if present (and not a JWK)
  if (JS_IsObject(key_input)) {
    JSValue kty = JS_GetPropertyStr(ctx, key_input, "kty");
    bool has_kty = !JS_IsUndefined(kty);
    JS_FreeValue(ctx, kty);
    if (!has_kty) {
      JSValue inner = JS_GetPropertyStr(ctx, key_input, "key");
      if (!JS_IsUndefined(inner)) key_input = inner;  // borrowed; valid for call duration
    }
  }

  // Case 1: Input is already a KeyObject - just return it if it's a public key
  if (JS_IsObject(key_input)) {
    JSNodeKeyObject* existing_keyobj = JS_GetOpaque(key_input, js_node_keyobject_class_id);
    if (existing_keyobj) {
      // Verify it's a public key
      JSValue type_val = JS_GetPropertyStr(ctx, existing_keyobj->crypto_key, "type");
      const char* type = JS_ToCString(ctx, type_val);
      JS_FreeValue(ctx, type_val);

      if (strcmp(type, "public") == 0) {
        JS_FreeCString(ctx, type);
        return JS_DupValue(ctx, key_input);
      }
      JS_FreeCString(ctx, type);

      // Node.js derives the public key from a private KeyObject
      // (createPublicKey(privateKey)). Export the stored private DER and
      // re-import it as SPKI.
      JSValue kd = JS_GetPropertyStr(ctx, existing_keyobj->crypto_key, "__keyData");
      size_t n = 0;
      uint8_t* p = JS_GetArrayBuffer(ctx, &n, kd);
      JS_FreeValue(ctx, kd);
      if (p && n > 0) {
        JSValue spki_promise =
            jsrt_export_spki_key(ctx, (const uint8_t*)p, n);
        JSValue spki = jsrt_subtle_promise_get_sync(ctx, spki_promise);
        if (!JS_IsException(spki)) {
          size_t sn = 0;
          uint8_t* sp = JS_GetArrayBuffer(ctx, &sn, spki);
          if (sp && sn > 0) {
            JSValue alg = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, alg, "name", JS_NewString(ctx, "RSASSA-PKCS1-v1_5"));
            JS_SetPropertyStr(ctx, alg, "hash", JS_NewString(ctx, "SHA-256"));
            JSValue usages = JS_NewArray(ctx);
            JS_SetPropertyUint32(ctx, usages, 0, JS_NewString(ctx, "verify"));
            JSValue args[5] = {JS_NewString(ctx, "spki"),
                               JS_NewArrayBufferCopy(ctx, sp, sn), alg,
                               JS_NewBool(ctx, true), usages};
            JSValue imp_promise = jsrt_subtle_importKey(ctx, JS_UNDEFINED, 5, args);
            JS_FreeValue(ctx, args[0]);
            JS_FreeValue(ctx, args[1]);
            JS_FreeValue(ctx, args[2]);
            JS_FreeValue(ctx, args[3]);
            JS_FreeValue(ctx, args[4]);
            JSValue imp = jsrt_subtle_promise_get_sync(ctx, imp_promise);
            JS_FreeValue(ctx, spki);
            if (!JS_IsException(imp)) {
              JSValue ko = js_node_keyobject_from_cryptokey(ctx, imp);
              JS_FreeValue(ctx, imp);
              return ko;
            }
          } else {
            JS_FreeValue(ctx, spki);
          }
        }
      }
      return JS_ThrowTypeError(ctx, "Input KeyObject is not a public key");
    }

    // Case 2: Input is a JWK object
    JSValue kty_val = JS_GetPropertyStr(ctx, key_input, "kty");
    if (!JS_IsUndefined(kty_val)) {
      JS_FreeValue(ctx, kty_val);

      // Determine algorithm from JWK
      JSValue alg_val = JS_GetPropertyStr(ctx, key_input, "alg");
      const char* alg_str = NULL;
      if (!JS_IsUndefined(alg_val)) {
        alg_str = JS_ToCString(ctx, alg_val);
      }
      JS_FreeValue(ctx, alg_val);

      // Map JWK alg to WebCrypto algorithm
      const char* webcrypto_alg = "RSASSA-PKCS1-v1_5";  // Default
      const char* hash = "SHA-256";

      if (alg_str) {
        if (strcmp(alg_str, "RS256") == 0) {
          webcrypto_alg = "RSASSA-PKCS1-v1_5";
          hash = "SHA-256";
        } else if (strcmp(alg_str, "RS384") == 0) {
          webcrypto_alg = "RSASSA-PKCS1-v1_5";
          hash = "SHA-384";
        } else if (strcmp(alg_str, "RS512") == 0) {
          webcrypto_alg = "RSASSA-PKCS1-v1_5";
          hash = "SHA-512";
        } else if (strcmp(alg_str, "ES256") == 0) {
          webcrypto_alg = "ECDSA";
          hash = "SHA-256";
        } else if (strcmp(alg_str, "ES384") == 0) {
          webcrypto_alg = "ECDSA";
          hash = "SHA-384";
        } else if (strcmp(alg_str, "ES512") == 0) {
          webcrypto_alg = "ECDSA";
          hash = "SHA-512";
        }
        JS_FreeCString(ctx, alg_str);
      }

      // Call WebCrypto importKey with JWK. We call the underlying C function
      // (jsrt_subtle_importKey) directly so we can return the KeyObject
      // synchronously, as required by Node.js createPublicKey().
      JSValue alg = JS_NewObject(ctx);
      JS_SetPropertyStr(ctx, alg, "name", JS_NewString(ctx, webcrypto_alg));
      JS_SetPropertyStr(ctx, alg, "hash", JS_NewString(ctx, hash));

      JSValue usages = JS_NewArray(ctx);
      JS_SetPropertyUint32(ctx, usages, 0, JS_NewString(ctx, "verify"));

      JSValue args[5];
      args[0] = JS_NewString(ctx, "jwk");
      args[1] = JS_DupValue(ctx, key_input);
      args[2] = alg;
      args[3] = JS_NewBool(ctx, true);  // extractable
      args[4] = usages;

      JSValue crypto_key_promise = jsrt_subtle_importKey(ctx, JS_UNDEFINED, 5, args);

      JS_FreeValue(ctx, args[0]);
      JS_FreeValue(ctx, args[1]);
      JS_FreeValue(ctx, args[2]);
      JS_FreeValue(ctx, args[3]);
      JS_FreeValue(ctx, args[4]);

      // Synchronously unwrap the CryptoKey from the SubtleCrypto Promise.
      JSValue crypto_key = jsrt_subtle_promise_get_sync(ctx, crypto_key_promise);
      if (JS_IsException(crypto_key)) {
        return crypto_key;  // error already thrown on ctx
      }

      // Wrap the CryptoKey in a Node.js KeyObject and return it synchronously.
      JSValue result = js_node_keyobject_from_cryptokey(ctx, crypto_key);
      JS_FreeValue(ctx, crypto_key);

      return result;
    }
  }

  // Case 3/4: PEM string or DER buffer (optionally wrapped in {key, format, type})
  return jsrt_node_import_key_der_pem(ctx, raw_input, false);
}

// createPrivateKey(key)
JSValue js_crypto_create_private_key(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "createPrivateKey requires at least 1 argument");
  }

  JSValue key_input = argv[0];
  JSValue raw_input = argv[0];
  // Node supports createPrivateKey({key, format, type}) — unwrap .key if present (and not a JWK)
  if (JS_IsObject(key_input)) {
    JSValue kty = JS_GetPropertyStr(ctx, key_input, "kty");
    bool has_kty = !JS_IsUndefined(kty);
    JS_FreeValue(ctx, kty);
    if (!has_kty) {
      JSValue inner = JS_GetPropertyStr(ctx, key_input, "key");
      if (!JS_IsUndefined(inner)) key_input = inner;  // borrowed; valid for call duration
    }
  }

  // Case 1: Input is already a KeyObject - just return it if it's a private key
  if (JS_IsObject(key_input)) {
    JSNodeKeyObject* existing_keyobj = JS_GetOpaque(key_input, js_node_keyobject_class_id);
    if (existing_keyobj) {
      // Verify it's a private key
      JSValue type_val = JS_GetPropertyStr(ctx, existing_keyobj->crypto_key, "type");
      const char* type = JS_ToCString(ctx, type_val);
      JS_FreeValue(ctx, type_val);

      if (strcmp(type, "private") == 0) {
        JS_FreeCString(ctx, type);
        return JS_DupValue(ctx, key_input);
      }
      JS_FreeCString(ctx, type);
      return JS_ThrowTypeError(ctx, "Input KeyObject is not a private key");
    }

    // Case 2: Input is a JWK object
    JSValue kty_val = JS_GetPropertyStr(ctx, key_input, "kty");
    if (!JS_IsUndefined(kty_val)) {
      JS_FreeValue(ctx, kty_val);

      // Determine algorithm from JWK
      JSValue alg_val = JS_GetPropertyStr(ctx, key_input, "alg");
      const char* alg_str = NULL;
      if (!JS_IsUndefined(alg_val)) {
        alg_str = JS_ToCString(ctx, alg_val);
      }
      JS_FreeValue(ctx, alg_val);

      // Map JWK alg to WebCrypto algorithm
      const char* webcrypto_alg = "RSASSA-PKCS1-v1_5";  // Default
      const char* hash = "SHA-256";

      if (alg_str) {
        if (strcmp(alg_str, "RS256") == 0) {
          webcrypto_alg = "RSASSA-PKCS1-v1_5";
          hash = "SHA-256";
        } else if (strcmp(alg_str, "RS384") == 0) {
          webcrypto_alg = "RSASSA-PKCS1-v1_5";
          hash = "SHA-384";
        } else if (strcmp(alg_str, "RS512") == 0) {
          webcrypto_alg = "RSASSA-PKCS1-v1_5";
          hash = "SHA-512";
        } else if (strcmp(alg_str, "ES256") == 0) {
          webcrypto_alg = "ECDSA";
          hash = "SHA-256";
        } else if (strcmp(alg_str, "ES384") == 0) {
          webcrypto_alg = "ECDSA";
          hash = "SHA-384";
        } else if (strcmp(alg_str, "ES512") == 0) {
          webcrypto_alg = "ECDSA";
          hash = "SHA-512";
        }
        JS_FreeCString(ctx, alg_str);
      }

      // Call WebCrypto importKey with JWK. We call the underlying C function
      // (jsrt_subtle_importKey) directly so we can return the KeyObject
      // synchronously, as required by Node.js createPrivateKey().
      JSValue alg = JS_NewObject(ctx);
      JS_SetPropertyStr(ctx, alg, "name", JS_NewString(ctx, webcrypto_alg));
      JS_SetPropertyStr(ctx, alg, "hash", JS_NewString(ctx, hash));

      JSValue usages = JS_NewArray(ctx);
      JS_SetPropertyUint32(ctx, usages, 0, JS_NewString(ctx, "sign"));

      JSValue args[5];
      args[0] = JS_NewString(ctx, "jwk");
      args[1] = JS_DupValue(ctx, key_input);
      args[2] = alg;
      args[3] = JS_NewBool(ctx, true);  // extractable
      args[4] = usages;

      JSValue crypto_key_promise = jsrt_subtle_importKey(ctx, JS_UNDEFINED, 5, args);

      JS_FreeValue(ctx, args[0]);
      JS_FreeValue(ctx, args[1]);
      JS_FreeValue(ctx, args[2]);
      JS_FreeValue(ctx, args[3]);
      JS_FreeValue(ctx, args[4]);

      // Synchronously unwrap the CryptoKey from the SubtleCrypto Promise.
      JSValue crypto_key = jsrt_subtle_promise_get_sync(ctx, crypto_key_promise);
      if (JS_IsException(crypto_key)) {
        return crypto_key;  // error already thrown on ctx
      }

      // Wrap the CryptoKey in a Node.js KeyObject and return it synchronously.
      JSValue result = js_node_keyobject_from_cryptokey(ctx, crypto_key);
      JS_FreeValue(ctx, crypto_key);

      return result;
    }
  }

  // Case 3/4: PEM string or DER buffer (optionally wrapped in {key, format, type})
  return jsrt_node_import_key_der_pem(ctx, raw_input, true);
}

//==============================================================================
// Key Generation APIs
//==============================================================================

// generateKeyPairSync(type, options)
JSValue js_crypto_generate_keypair_sync(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "generateKeyPairSync requires at least 1 argument");
  }

  // Get key type
  const char* type = JS_ToCString(ctx, argv[0]);
  if (!type) {
    return JS_ThrowTypeError(ctx, "Key type must be a string");
  }

  // Parse options object
  JSValue options = argc > 1 ? argv[1] : JS_UNDEFINED;

  // Variables for algorithm configuration
  const char* webcrypto_alg = NULL;
  JSValue alg_obj = JS_NewObject(ctx);
  JSValue usages_public = JS_NewArray(ctx);
  JSValue usages_private = JS_NewArray(ctx);

  // Configure based on key type
  if (strcmp(type, "rsa") == 0 || strcmp(type, "rsa-pss") == 0) {
    // RSA key generation
    int modulus_length = 2048;  // Default
    JSValue public_exponent = JS_UNDEFINED;

    if (JS_IsObject(options)) {
      // Get modulusLength
      JSValue ml_val = JS_GetPropertyStr(ctx, options, "modulusLength");
      if (!JS_IsUndefined(ml_val)) {
        JS_ToInt32(ctx, &modulus_length, ml_val);
      }
      JS_FreeValue(ctx, ml_val);

      // Get publicExponent (optional)
      public_exponent = JS_GetPropertyStr(ctx, options, "publicExponent");
    }

    // Set algorithm
    if (strcmp(type, "rsa-pss") == 0) {
      webcrypto_alg = "RSA-PSS";
    } else {
      webcrypto_alg = "RSASSA-PKCS1-v1_5";
    }

    JS_SetPropertyStr(ctx, alg_obj, "name", JS_NewString(ctx, webcrypto_alg));
    JS_SetPropertyStr(ctx, alg_obj, "modulusLength", JS_NewInt32(ctx, modulus_length));

    // Set publicExponent (default to 65537 = [0x01, 0x00, 0x01])
    if (JS_IsUndefined(public_exponent)) {
      JSValue exp_array = JS_NewArrayBufferCopy(ctx, (const uint8_t[]){0x01, 0x00, 0x01}, 3);
      JS_SetPropertyStr(ctx, alg_obj, "publicExponent", exp_array);
    } else {
      JS_SetPropertyStr(ctx, alg_obj, "publicExponent", public_exponent);
    }

    JS_SetPropertyStr(ctx, alg_obj, "hash", JS_NewString(ctx, "SHA-256"));

    // Usages
    JS_SetPropertyUint32(ctx, usages_public, 0, JS_NewString(ctx, "verify"));
    JS_SetPropertyUint32(ctx, usages_private, 0, JS_NewString(ctx, "sign"));

  } else if (strcmp(type, "ec") == 0) {
    // EC key generation
    const char* named_curve = "P-256";  // Default

    if (JS_IsObject(options)) {
      JSValue nc_val = JS_GetPropertyStr(ctx, options, "namedCurve");
      if (!JS_IsUndefined(nc_val)) {
        named_curve = JS_ToCString(ctx, nc_val);
        JS_FreeValue(ctx, nc_val);
      } else {
        JS_FreeValue(ctx, nc_val);
      }
    }

    webcrypto_alg = "ECDSA";
    JS_SetPropertyStr(ctx, alg_obj, "name", JS_NewString(ctx, webcrypto_alg));
    JS_SetPropertyStr(ctx, alg_obj, "namedCurve", JS_NewString(ctx, named_curve));

    // Usages
    JS_SetPropertyUint32(ctx, usages_public, 0, JS_NewString(ctx, "verify"));
    JS_SetPropertyUint32(ctx, usages_private, 0, JS_NewString(ctx, "sign"));

  } else if (strcmp(type, "ed25519") == 0) {
    // Ed25519 key generation
    webcrypto_alg = "Ed25519";
    JS_SetPropertyStr(ctx, alg_obj, "name", JS_NewString(ctx, webcrypto_alg));

    // Usages
    JS_SetPropertyUint32(ctx, usages_public, 0, JS_NewString(ctx, "verify"));
    JS_SetPropertyUint32(ctx, usages_private, 0, JS_NewString(ctx, "sign"));

  } else if (strcmp(type, "ed448") == 0) {
    // Ed448 key generation
    webcrypto_alg = "Ed448";
    JS_SetPropertyStr(ctx, alg_obj, "name", JS_NewString(ctx, webcrypto_alg));

    // Usages
    JS_SetPropertyUint32(ctx, usages_public, 0, JS_NewString(ctx, "verify"));
    JS_SetPropertyUint32(ctx, usages_private, 0, JS_NewString(ctx, "sign"));

  } else {
    JS_FreeCString(ctx, type);
    JS_FreeValue(ctx, alg_obj);
    JS_FreeValue(ctx, usages_public);
    JS_FreeValue(ctx, usages_private);
    return JS_ThrowTypeError(ctx, "Unsupported key type");
  }

  JS_FreeCString(ctx, type);

  // Call the WebCrypto SubtleCrypto generateKey C function directly.
  // jsrt_subtle_generateKey performs the key generation synchronously and
  // returns a Promise that is already resolved/rejected. We unwrap that
  // Promise below to provide a truly synchronous result, as required by
  // Node.js generateKeyPairSync().
  JSValue args[3];
  args[0] = alg_obj;
  args[1] = JS_NewBool(ctx, true);  // extractable

  // For key pairs, we need to combine usages
  JSValue combined_usages = JS_NewArray(ctx);
  JS_SetPropertyUint32(ctx, combined_usages, 0, JS_GetPropertyUint32(ctx, usages_public, 0));
  JS_SetPropertyUint32(ctx, combined_usages, 1, JS_GetPropertyUint32(ctx, usages_private, 0));
  args[2] = combined_usages;

  JSValue keypair_promise = jsrt_subtle_generateKey(ctx, JS_UNDEFINED, 3, args);

  JS_FreeValue(ctx, args[0]);
  JS_FreeValue(ctx, args[1]);
  JS_FreeValue(ctx, args[2]);
  JS_FreeValue(ctx, usages_public);
  JS_FreeValue(ctx, usages_private);

  // Synchronously unwrap the keypair result from the SubtleCrypto Promise.
  JSValue keypair = jsrt_subtle_promise_get_sync(ctx, keypair_promise);
  if (JS_IsException(keypair)) {
    return keypair;  // error already thrown on ctx
  }

  // keypair is { publicKey, privateKey } (each a CryptoKey object).
  JSValue public_crypto_key = JS_GetPropertyStr(ctx, keypair, "publicKey");
  JSValue private_crypto_key = JS_GetPropertyStr(ctx, keypair, "privateKey");
  JS_FreeValue(ctx, keypair);

  if (JS_IsException(public_crypto_key) || JS_IsUndefined(public_crypto_key) ||
      JS_IsException(private_crypto_key) || JS_IsUndefined(private_crypto_key)) {
    JS_FreeValue(ctx, public_crypto_key);
    JS_FreeValue(ctx, private_crypto_key);
    return JS_ThrowInternalError(ctx,
        "generateKey result did not contain publicKey/privateKey");
  }

  // Wrap each CryptoKey in a Node.js KeyObject.
  JSValue public_keyobj = js_node_keyobject_from_cryptokey(ctx, public_crypto_key);
  JS_FreeValue(ctx, public_crypto_key);

  if (JS_IsException(public_keyobj)) {
    JS_FreeValue(ctx, private_crypto_key);
    return public_keyobj;  // error already thrown on ctx
  }

  JSValue private_keyobj = js_node_keyobject_from_cryptokey(ctx, private_crypto_key);
  JS_FreeValue(ctx, private_crypto_key);

  if (JS_IsException(private_keyobj)) {
    JS_FreeValue(ctx, public_keyobj);
    return private_keyobj;  // error already thrown on ctx
  }

  // Build the { publicKey, privateKey } result object.
  JSValue result = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, result, "publicKey", public_keyobj);
  JS_SetPropertyStr(ctx, result, "privateKey", private_keyobj);

  return result;
}

// generateKeySync(type, options)
JSValue js_crypto_generate_key_sync(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "generateKeySync requires at least 1 argument");
  }

  // Get key type
  const char* type = JS_ToCString(ctx, argv[0]);
  if (!type) {
    return JS_ThrowTypeError(ctx, "Key type must be a string");
  }

  // Parse options object
  JSValue options = argc > 1 ? argv[1] : JS_UNDEFINED;

  // Variables for algorithm configuration
  const char* webcrypto_alg = NULL;
  JSValue alg_obj = JS_NewObject(ctx);
  JSValue usages = JS_NewArray(ctx);
  int key_length = 256;  // Default length in bits

  // Configure based on key type
  if (strcmp(type, "hmac") == 0) {
    // HMAC key generation
    const char* hash = "SHA-256";  // Default

    if (JS_IsObject(options)) {
      // Get length
      JSValue len_val = JS_GetPropertyStr(ctx, options, "length");
      if (!JS_IsUndefined(len_val)) {
        JS_ToInt32(ctx, &key_length, len_val);
      }
      JS_FreeValue(ctx, len_val);

      // Get hash algorithm
      JSValue hash_val = JS_GetPropertyStr(ctx, options, "hash");
      if (!JS_IsUndefined(hash_val)) {
        hash = JS_ToCString(ctx, hash_val);
        JS_FreeValue(ctx, hash_val);
      } else {
        JS_FreeValue(ctx, hash_val);
      }
    }

    webcrypto_alg = "HMAC";
    JS_SetPropertyStr(ctx, alg_obj, "name", JS_NewString(ctx, webcrypto_alg));
    JS_SetPropertyStr(ctx, alg_obj, "hash", JS_NewString(ctx, hash));
    JS_SetPropertyStr(ctx, alg_obj, "length", JS_NewInt32(ctx, key_length));

    // Usages
    JS_SetPropertyUint32(ctx, usages, 0, JS_NewString(ctx, "sign"));
    JS_SetPropertyUint32(ctx, usages, 1, JS_NewString(ctx, "verify"));

  } else if (strcmp(type, "aes") == 0 || strcmp(type, "aes-cbc") == 0 || strcmp(type, "aes-gcm") == 0) {
    // AES key generation
    if (JS_IsObject(options)) {
      JSValue len_val = JS_GetPropertyStr(ctx, options, "length");
      if (!JS_IsUndefined(len_val)) {
        JS_ToInt32(ctx, &key_length, len_val);
      }
      JS_FreeValue(ctx, len_val);
    }

    // Validate AES key length (128, 192, or 256 bits)
    if (key_length != 128 && key_length != 192 && key_length != 256) {
      JS_FreeCString(ctx, type);
      JS_FreeValue(ctx, alg_obj);
      JS_FreeValue(ctx, usages);
      return JS_ThrowTypeError(ctx, "AES key length must be 128, 192, or 256 bits");
    }

    if (strcmp(type, "aes-gcm") == 0) {
      webcrypto_alg = "AES-GCM";
    } else if (strcmp(type, "aes-cbc") == 0) {
      webcrypto_alg = "AES-CBC";
    } else {
      webcrypto_alg = "AES-GCM";  // Default to GCM
    }

    JS_SetPropertyStr(ctx, alg_obj, "name", JS_NewString(ctx, webcrypto_alg));
    JS_SetPropertyStr(ctx, alg_obj, "length", JS_NewInt32(ctx, key_length));

    // Usages
    JS_SetPropertyUint32(ctx, usages, 0, JS_NewString(ctx, "encrypt"));
    JS_SetPropertyUint32(ctx, usages, 1, JS_NewString(ctx, "decrypt"));

  } else {
    JS_FreeCString(ctx, type);
    JS_FreeValue(ctx, alg_obj);
    JS_FreeValue(ctx, usages);
    return JS_ThrowTypeError(ctx, "Unsupported key type for symmetric key generation");
  }

  JS_FreeCString(ctx, type);

  // Call the WebCrypto SubtleCrypto generateKey C function directly.
  // jsrt_subtle_generateKey performs the key generation synchronously and
  // returns a Promise that is already resolved/rejected. We unwrap that
  // Promise below to provide a truly synchronous result, as required by
  // Node.js generateKeySync().
  JSValue args[3];
  args[0] = alg_obj;
  args[1] = JS_NewBool(ctx, true);  // extractable
  args[2] = usages;

  JSValue key_promise = jsrt_subtle_generateKey(ctx, JS_UNDEFINED, 3, args);

  JS_FreeValue(ctx, args[0]);
  JS_FreeValue(ctx, args[1]);
  JS_FreeValue(ctx, args[2]);

  // Synchronously unwrap the CryptoKey from the SubtleCrypto Promise.
  JSValue crypto_key = jsrt_subtle_promise_get_sync(ctx, key_promise);
  if (JS_IsException(crypto_key)) {
    return crypto_key;  // error already thrown on ctx
  }

  // Wrap the CryptoKey in a Node.js KeyObject and return it synchronously.
  JSValue result = js_node_keyobject_from_cryptokey(ctx, crypto_key);
  JS_FreeValue(ctx, crypto_key);

  return result;
}

//==============================================================================
// Node.js RSA public/private encrypt/decrypt (RSA-PKCS1-v1_5)
// 复用 WebCrypto CryptoKey 的 __keyData (DER) 与 crypto_rsa.c 底层实现
//==============================================================================

// Minimal base64 decoder (skips whitespace); returns malloc'd buffer, sets out_len
static uint8_t* jsrt_node_b64_decode(const char* input, size_t input_len, size_t* out_len) {
  static const int8_t tbl[256] = {
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
      -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
      -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1
  };
  uint8_t* out = (uint8_t*)malloc(input_len * 3 / 4 + 4);
  if (!out) return NULL;
  size_t oi = 0;
  int acc = 0, bits = 0;
  for (size_t i = 0; i < input_len; i++) {
    unsigned char c = (unsigned char)input[i];
    if (c == '=' ) break;
    int8_t v = (c < 128) ? tbl[c] : -1;
    if (v < 0) continue;  // skip whitespace / header chars
    acc = (acc << 6) | v;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out[oi++] = (uint8_t)((acc >> bits) & 0xFF);
    }
  }
  *out_len = oi;
  return out;
}

// Extract DER key bytes for RSA ops. Accepts:
//  - Node KeyObject (opaque with .crypto_key.__keyData)
//  - PEM string (-----BEGIN ...-----)
//  - DER Buffer / TypedArray / ArrayBuffer
//  - options object {key, padding, oaepHash} with .key as above
// Returns 0 on success; *out_der is malloc'd (caller frees with free()).
static int jsrt_node_rsa_extract_der(JSContext* ctx, JSValueConst options, bool is_public,
                                     uint8_t** out_der, size_t* out_len, JSValueConst* out_padding_opt) {
  JSValue key_val = JS_UNDEFINED;

  if (JS_IsObject(options)) {
    // Node KeyObject? has crypto_key opaque
    JSNodeKeyObject* ko = JS_GetOpaque(options, js_node_keyobject_class_id);
    if (ko && !JS_IsUndefined(ko->crypto_key)) {
      JSValue kd = JS_GetPropertyStr(ctx, ko->crypto_key, "__keyData");
      size_t n = 0;
      uint8_t* p = JS_GetArrayBuffer(ctx, &n, kd);
      if (p && n > 0) {
        uint8_t* copy = (uint8_t*)malloc(n);
        if (copy) { memcpy(copy, p, n); *out_der = copy; *out_len = n; }
        JS_FreeValue(ctx, kd);
        return copy ? 0 : -1;
      }
      JS_FreeValue(ctx, kd);
      return -1;
    }
    // options object {key, padding, ...}
    key_val = JS_GetPropertyStr(ctx, options, "key");
    if (out_padding_opt) {
      JSValue pad = JS_GetPropertyStr(ctx, options, "padding");
      if (!JS_IsUndefined(pad)) *out_padding_opt = pad;  // transfer ownership
    }
  } else {
    key_val = JS_DupValue(ctx, options);
  }

  int rc = -1;
  // If key_val is itself a Node KeyObject, extract its CryptoKey __keyData (DER)
  if (JS_IsObject(key_val)) {
    JSNodeKeyObject* ko2 = JS_GetOpaque(key_val, js_node_keyobject_class_id);
    if (ko2 && !JS_IsUndefined(ko2->crypto_key)) {
      JSValue kd = JS_GetPropertyStr(ctx, ko2->crypto_key, "__keyData");
      size_t n = 0;
      uint8_t* p = JS_GetArrayBuffer(ctx, &n, kd);
      if (p && n > 0) {
        *out_der = (uint8_t*)malloc(n);
        if (*out_der) { memcpy(*out_der, p, n); *out_len = n; rc = 0; }
      }
      JS_FreeValue(ctx, kd);
      JS_FreeValue(ctx, key_val);
      return rc;
    }
  }
  if (rc == 0) { JS_FreeValue(ctx, key_val); return 0; }

  if (JS_IsString(key_val)) {
    const char* pem = JS_ToCString(ctx, key_val);
    if (pem) {
      // Locate base64 body: find first newline after BEGIN, end at -----END
      const char* body = strchr(pem, '\n');
      const char* end = strstr(pem, "-----END");
      if (body && end && end > body) {
        size_t b64len = (size_t)(end - body);
        *out_der = jsrt_node_b64_decode(body, b64len, out_len);
        rc = *out_der ? 0 : -1;
      }
      JS_FreeCString(ctx, pem);
    }
  } else if (!JS_IsUndefined(key_val)) {
    // DER Buffer / TypedArray / DataView / ArrayBuffer / SAB: unified extract.
    jsrt_str_t key_view;
    if (!JS_IsException(jsrt_typed_array_data(ctx, key_val, &key_view)) && key_view.length > 0) {
      *out_der = (uint8_t*)malloc(key_view.length);
      if (*out_der) { memcpy(*out_der, key_view.start, key_view.length); *out_len = key_view.length; rc = 0; }
    }
  }
  JS_FreeValue(ctx, key_val);
  return rc;
}

// Core RSA crypt: direction encrypt/decrypt, key public/private, PKCS1-v1_5 padding
static JSValue js_node_rsa_crypt(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv,
                                 bool do_encrypt, bool use_public_key) {
  if (argc < 2) return JS_ThrowTypeError(ctx, "RSA operation requires 2 arguments");
  JSValue pad_opt = JS_UNDEFINED;
  uint8_t* der = NULL;
  size_t der_len = 0;
  if (jsrt_node_rsa_extract_der(ctx, argv[0], use_public_key, &der, &der_len, &pad_opt) != 0 || !der) {
    if (!JS_IsUndefined(pad_opt)) JS_FreeValue(ctx, pad_opt);
    return JS_ThrowTypeError(ctx, "Invalid RSA key");
  }

  // Input buffer: unified extract (Buffer / TypedArray / DataView / AB / SAB).
  jsrt_str_t in_view;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[1], &in_view))) {
    free(der);
    if (!JS_IsUndefined(pad_opt)) JS_FreeValue(ctx, pad_opt);
    return JS_ThrowTypeError(ctx, "Data must be a Buffer or TypedArray");
  }
  uint8_t* in = (uint8_t*)in_view.start;
  size_t in_len = in_view.length;

  // Load EVP_PKEY from DER: public => SPKI(d2i_PUBKEY), private => try PKCS8 then PKCS1
  void* rsa_key = NULL;
  if (use_public_key) {
    rsa_key = jsrt_crypto_rsa_create_public_key_from_der(der, der_len);
  } else {
    rsa_key = jsrt_crypto_rsa_create_private_key_from_der(der, der_len);
  }
  if (!rsa_key) {
    // PKCS8 fallback: sync importKey -> __keyData is PKCS1; retry
    JSValue crypto_key = JS_UNDEFINED;
    JSValue alg = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, alg, "name", JS_NewString(ctx, "RSA-PKCS1-v1_5"));
    JS_SetPropertyStr(ctx, alg, "hash", JS_NewString(ctx, "SHA-256"));
    JSValue usages = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, usages, 0, JS_NewString(ctx, use_public_key ? "encrypt" : "decrypt"));
    JSValue der_buf = JS_NewArrayBufferCopy(ctx, der, der_len);
    JSValue args[5] = { JS_NewString(ctx, use_public_key ? "spki" : "pkcs8"), der_buf, alg,
                        JS_NewBool(ctx, true), usages };
    JSValue p = jsrt_subtle_importKey(ctx, JS_UNDEFINED, 5, args);
    JS_FreeValue(ctx, args[0]); JS_FreeValue(ctx, args[1]); JS_FreeValue(ctx, args[2]);
    JS_FreeValue(ctx, args[3]); JS_FreeValue(ctx, args[4]);
    crypto_key = jsrt_subtle_promise_get_sync(ctx, p);
    if (!JS_IsException(crypto_key)) {
      JSValue kd = JS_GetPropertyStr(ctx, crypto_key, "__keyData");
      size_t n2 = 0; uint8_t* p2 = JS_GetArrayBuffer(ctx, &n2, kd);
      if (p2 && n2 > 0) {
        if (use_public_key) rsa_key = jsrt_crypto_rsa_create_public_key_from_der(p2, n2);
        else rsa_key = jsrt_crypto_rsa_create_private_key_from_der(p2, n2);
      }
      JS_FreeValue(ctx, kd);
    }
    JS_FreeValue(ctx, crypto_key);
  }
  free(der);
  if (!JS_IsUndefined(pad_opt)) JS_FreeValue(ctx, pad_opt);
  if (!rsa_key) {
    JS_ThrowTypeError(ctx, "Invalid RSA key data");
    return JS_EXCEPTION;
  }

  jsrt_rsa_params_t params;
  memset(&params, 0, sizeof(params));
  params.algorithm = JSRT_RSA_PKCS1_V1_5;
  params.hash_algorithm = JSRT_RSA_HASH_SHA256;
  params.rsa_key = rsa_key;

  // Node.js `padding` option: 1 = RSA_PKCS1_PADDING, 3 = RSA_NO_PADDING, 4 = RSA_PKCS1_OAEP_PADDING.
  int padding = 1;
  if (!JS_IsUndefined(pad_opt)) {
    int32_t pv = 1;
    if (JS_ToInt32(ctx, &pv, pad_opt) == 0 && pv > 0) padding = pv;
  }

  uint8_t* out = NULL;
  size_t out_len = 0;
  int result;
  // Raw RSA entry points (RSA_*_encrypt / RSA_*_decrypt) cover all four Node
  // operations and honor the requested padding, including RSA_NO_PADDING.
  if (do_encrypt && !use_public_key) {
    result = jsrt_crypto_rsa_private_encrypt(rsa_key, in, in_len, padding, &out, &out_len);
  } else if (!do_encrypt && use_public_key) {
    result = jsrt_crypto_rsa_public_decrypt(rsa_key, in, in_len, padding, &out, &out_len);
  } else if (do_encrypt) {
    result = jsrt_crypto_rsa_public_encrypt(rsa_key, in, in_len, padding, &out, &out_len);
  } else {
    result = jsrt_crypto_rsa_private_decrypt(rsa_key, in, in_len, padding, &out, &out_len);
  }

  // Free EVP_PKEY via public helper (avoids dlsym handle visibility here)
  jsrt_crypto_rsa_free_key(rsa_key);

  if (result != 0 || !out) {
    JS_ThrowInternalError(ctx, "RSA operation failed");
    return JS_EXCEPTION;
  }

  // Node.js returns a Buffer (not a raw ArrayBuffer). Wrap via global Buffer.from(arrayBuffer).
  JSValue ab = JS_NewArrayBufferCopy(ctx, out, out_len);
  free(out);
  if (JS_IsException(ab)) return ab;
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue buffer_ctor = JS_GetPropertyStr(ctx, global, "Buffer");
  if (!JS_IsUndefined(buffer_ctor)) {
    JSValue from_fn = JS_GetPropertyStr(ctx, buffer_ctor, "from");
    if (JS_IsFunction(ctx, from_fn)) {
      JSValue args[1] = { ab };
      JSValue buf = JS_Call(ctx, from_fn, buffer_ctor, 1, args);
      JS_FreeValue(ctx, args[0]);
      JS_FreeValue(ctx, from_fn);
      JS_FreeValue(ctx, buffer_ctor);
      JS_FreeValue(ctx, global);
      return buf;  // ownership of ab transferred to Buffer view
    }
    JS_FreeValue(ctx, from_fn);
    JS_FreeValue(ctx, buffer_ctor);
  }
  JS_FreeValue(ctx, global);
  return ab;  // fallback: raw ArrayBuffer
}

static JSValue js_node_crypto_publicEncrypt(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  return js_node_rsa_crypt(ctx, this_val, argc, argv, true, true);
}
static JSValue js_node_crypto_privateDecrypt(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  return js_node_rsa_crypt(ctx, this_val, argc, argv, false, false);
}
static JSValue js_node_crypto_privateEncrypt(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  return js_node_rsa_crypt(ctx, this_val, argc, argv, true, false);
}
static JSValue js_node_crypto_publicDecrypt(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  return js_node_rsa_crypt(ctx, this_val, argc, argv, false, true);
}

//==============================================================================
// Node.js top-level helpers: sign / verify / hash / randomFillSync
//==============================================================================

// Wrap a malloc'd byte buffer as a Node Buffer via global Buffer.from()
static JSValue jsrt_node_bytes_to_buffer(JSContext* ctx, uint8_t* data, size_t len) {
  JSValue ab = JS_NewArrayBufferCopy(ctx, data, len);
  free(data);
  if (JS_IsException(ab)) return ab;
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue buffer_ctor = JS_GetPropertyStr(ctx, global, "Buffer");
  if (!JS_IsUndefined(buffer_ctor)) {
    JSValue from_fn = JS_GetPropertyStr(ctx, buffer_ctor, "from");
    if (JS_IsFunction(ctx, from_fn)) {
      JSValue args[1] = { ab };
      JSValue buf = JS_Call(ctx, from_fn, buffer_ctor, 1, args);
      JS_FreeValue(ctx, args[0]);
      JS_FreeValue(ctx, from_fn);
      JS_FreeValue(ctx, buffer_ctor);
      JS_FreeValue(ctx, global);
      return buf;
    }
    JS_FreeValue(ctx, from_fn);
    JS_FreeValue(ctx, buffer_ctor);
  }
  JS_FreeValue(ctx, global);
  return ab;
}

// crypto.sign(algorithm, data, key)
static JSValue js_node_crypto_sign(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 3) return JS_ThrowTypeError(ctx, "sign requires 3 arguments");
  const char* alg_name = JS_ToCString(ctx, argv[0]);
  if (!alg_name) return JS_EXCEPTION;
  jsrt_rsa_hash_algorithm_t hash_alg = jsrt_crypto_parse_rsa_hash_algorithm(alg_name);
  JS_FreeCString(ctx, alg_name);

  uint8_t* der = NULL; size_t der_len = 0;
  JSValue pad_opt = JS_UNDEFINED;
  if (jsrt_node_rsa_extract_der(ctx, argv[2], false, &der, &der_len, &pad_opt) != 0 || !der) {
    return JS_ThrowTypeError(ctx, "Invalid signing key");
  }
  void* rsa_key = jsrt_crypto_rsa_create_private_key_from_der(der, der_len);
  if (!rsa_key) {
    // PKCS8 fallback via subtle importKey
    JSValue alg = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, alg, "name", JS_NewString(ctx, "RSASSA-PKCS1-v1_5"));
    JS_SetPropertyStr(ctx, alg, "hash", JS_NewString(ctx, "SHA-256"));
    JSValue usages = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, usages, 0, JS_NewString(ctx, "sign"));
    JSValue der_buf = JS_NewArrayBufferCopy(ctx, der, der_len);
    JSValue args[5] = { JS_NewString(ctx, "pkcs8"), der_buf, alg, JS_NewBool(ctx, true), usages };
    JSValue p = jsrt_subtle_importKey(ctx, JS_UNDEFINED, 5, args);
    JS_FreeValue(ctx, args[0]); JS_FreeValue(ctx, args[1]); JS_FreeValue(ctx, args[2]);
    JS_FreeValue(ctx, args[3]); JS_FreeValue(ctx, args[4]);
    JSValue ck = jsrt_subtle_promise_get_sync(ctx, p);
    if (!JS_IsException(ck)) {
      JSValue kd = JS_GetPropertyStr(ctx, ck, "__keyData");
      size_t n2 = 0; uint8_t* p2 = JS_GetArrayBuffer(ctx, &n2, kd);
      if (p2 && n2 > 0) rsa_key = jsrt_crypto_rsa_create_private_key_from_der(p2, n2);
      JS_FreeValue(ctx, kd);
    }
    JS_FreeValue(ctx, ck);
  }
  free(der);
  if (!JS_IsUndefined(pad_opt)) JS_FreeValue(ctx, pad_opt);
  if (!rsa_key) return JS_ThrowTypeError(ctx, "Invalid signing key");

  jsrt_str_t in_view;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[1], &in_view))) {
    jsrt_crypto_rsa_free_key(rsa_key); return JS_ThrowTypeError(ctx, "Data must be Buffer");
  }
  uint8_t* in = (uint8_t*)in_view.start;
  size_t in_len = in_view.length;

  jsrt_rsa_params_t params; memset(&params, 0, sizeof(params));
  params.algorithm = JSRT_RSASSA_PKCS1_V1_5;
  params.hash_algorithm = hash_alg;
  params.rsa_key = rsa_key;
  uint8_t* sig = NULL; size_t sig_len = 0;
  int r = jsrt_crypto_rsa_sign(&params, in, in_len, &sig, &sig_len);
  jsrt_crypto_rsa_free_key(rsa_key);
  if (r != 0 || !sig) { JS_ThrowInternalError(ctx, "sign failed"); return JS_EXCEPTION; }
  return jsrt_node_bytes_to_buffer(ctx, sig, sig_len);
}

// crypto.verify(algorithm, data, key, signature)
static JSValue js_node_crypto_verify(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 4) return JS_ThrowTypeError(ctx, "verify requires 4 arguments");
  const char* alg_name = JS_ToCString(ctx, argv[0]);
  if (!alg_name) return JS_EXCEPTION;
  jsrt_rsa_hash_algorithm_t hash_alg = jsrt_crypto_parse_rsa_hash_algorithm(alg_name);
  JS_FreeCString(ctx, alg_name);

  uint8_t* der = NULL; size_t der_len = 0; JSValue pad_opt = JS_UNDEFINED;
  if (jsrt_node_rsa_extract_der(ctx, argv[2], true, &der, &der_len, &pad_opt) != 0 || !der) {
    return JS_ThrowTypeError(ctx, "Invalid verification key");
  }
  void* rsa_key = jsrt_crypto_rsa_create_public_key_from_der(der, der_len);
  free(der);
  if (!JS_IsUndefined(pad_opt)) JS_FreeValue(ctx, pad_opt);
  if (!rsa_key) return JS_ThrowTypeError(ctx, "Invalid verification key");

  // Extract data & signature via unified helper. On wrong-typed input Node's
  // crypto.verify returns false (rather than throwing) once the key is valid.
  jsrt_str_t data_view, sig_view;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[1], &data_view)) ||
      JS_IsException(jsrt_typed_array_data(ctx, argv[3], &sig_view))) {
    jsrt_crypto_rsa_free_key(rsa_key);
    return JS_NewBool(ctx, false);
  }
  jsrt_rsa_params_t params; memset(&params, 0, sizeof(params));
  params.algorithm = JSRT_RSASSA_PKCS1_V1_5;
  params.hash_algorithm = hash_alg;
  params.rsa_key = rsa_key;
  bool valid = jsrt_crypto_rsa_verify(&params, data_view.start, data_view.length,
                                      sig_view.start, sig_view.length);
  jsrt_crypto_rsa_free_key(rsa_key);
  return JS_NewBool(ctx, valid);
}

// crypto.hash(algorithm, data[, outputEncoding])
static JSValue js_node_crypto_hash(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) return JS_ThrowTypeError(ctx, "hash requires 2 arguments");
  JSValue alg = JS_NewString(ctx, "SHA-256");
  const char* name = JS_ToCString(ctx, argv[0]);
  if (name) {
    // Normalize common lowercase/no-dash hash names to WebCrypto "SHA-xxx" form.
    const char* normalized = "SHA-256";
    if (strstr(name, "224") || strstr(name, "224")) normalized = "SHA-224";
    else if (strstr(name, "256")) normalized = "SHA-256";
    else if (strstr(name, "384")) normalized = "SHA-384";
    else if (strstr(name, "512")) normalized = "SHA-512";
    else if (strstr(name, "1") && (name[0] == 's' || name[0] == 'S')) normalized = "SHA-1";
    // If the name already matches a non-hash algorithm (md5 etc.), keep raw.
    if (strstr(name, "md5") || strstr(name, "MD5")) normalized = name;
    JS_FreeValue(ctx, alg);
    alg = JS_NewString(ctx, normalized);
    JS_FreeCString(ctx, name);
  }
  jsrt_crypto_algorithm_t a = jsrt_crypto_parse_algorithm(ctx, alg);
  // Fallback: raw name if normalization didn't match
  if (a == JSRT_CRYPTO_ALG_UNKNOWN && !JS_IsUndefined(argv[0])) {
    JS_FreeValue(ctx, alg);
    alg = JS_DupValue(ctx, argv[0]);
    a = jsrt_crypto_parse_algorithm(ctx, alg);
  }
  JS_FreeValue(ctx, alg);
  jsrt_str_t in_view;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[1], &in_view))) return JS_ThrowTypeError(ctx, "Data must be Buffer");
  uint8_t* in = (uint8_t*)in_view.start;
  size_t in_len = in_view.length;
  uint8_t* out = NULL; size_t out_len = 0;
  if (jsrt_crypto_digest_data(a, in, in_len, &out, &out_len) != 0 || !out) {
    JS_ThrowInternalError(ctx, "hash failed");
    return JS_EXCEPTION;
  }
  JSValue result = jsrt_node_bytes_to_buffer(ctx, out, out_len);
  // Node v22: crypto.hash(alg, data[, outputEncoding]) returns a hex STRING by
  // default. An explicit encoding is honored; 'buffer' returns the raw Buffer.
  const char* enc = NULL;
  int enc_owned = 0;
  if (argc >= 3 && !JS_IsUndefined(argv[2]) && !JS_IsNull(argv[2])) {
    enc = JS_ToCString(ctx, argv[2]);
    enc_owned = 1;
  }
  if (!enc) enc = "hex";
  if (strcmp(enc, "buffer") == 0) {
    if (enc_owned) JS_FreeCString(ctx, enc);
    return result;
  }
  JSValue toStringFn = JS_GetPropertyStr(ctx, result, "toString");
  JSValue e = JS_NewString(ctx, enc);
  JSValue str = JS_Call(ctx, toStringFn, result, 1, &e);
  JS_FreeValue(ctx, e);
  JS_FreeValue(ctx, toStringFn);
  if (enc_owned) JS_FreeCString(ctx, enc);
  JS_FreeValue(ctx, result);
  return str;
}

// crypto.randomFillSync(buffer[, offset[, size]])
static JSValue js_node_crypto_randomFillSync(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) return JS_ThrowTypeError(ctx, "randomFillSync requires buffer");
  // Extract the caller's buffer view (start already includes byteOffset).
  jsrt_str_t buf_view;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &buf_view)))
    return JS_ThrowTypeError(ctx, "randomFillSync requires buffer");

  size_t total = buf_view.length;
  uint8_t* buf = (uint8_t*)buf_view.start;
  size_t offset = 0, size = total;
  if (argc >= 2 && !JS_IsUndefined(argv[1])) {
    uint32_t o = 0;
    if (JS_ToUint32(ctx, &o, argv[1]) < 0) return JS_EXCEPTION;
    offset = o;
  }
  if (argc >= 3 && !JS_IsUndefined(argv[2])) {
    uint32_t sz = 0;
    if (JS_ToUint32(ctx, &sz, argv[2]) < 0) return JS_EXCEPTION;
    size = sz;
  }
  // Node standard: validate offset/size against the view length.
  if (offset > total) return JS_ThrowRangeError(ctx, "offset is out of bounds");
  if (size > total - offset) return JS_ThrowRangeError(ctx, "size is out of bounds");

  // Fill the caller's GC-owned backing store in place. Do NOT wrap it in a new
  // ArrayBuffer: the compat realloc callback would free caller-owned memory on
  // GC and double-free (Buffer.alloc already owns this data).
  if (size > 0) {
    if (RAND_bytes(buf + offset, (int)size) != 1) {
      FILE* f = fopen("/dev/urandom", "rb");
      if (!f) return JS_ThrowInternalError(ctx, "No source of cryptographic randomness available");
      size_t got = fread(buf + offset, 1, size, f);
      fclose(f);
      if (got != size) return JS_ThrowInternalError(ctx, "Failed to generate cryptographically secure random bytes");
    }
  }
  return JS_DupValue(ctx, argv[0]);
}
