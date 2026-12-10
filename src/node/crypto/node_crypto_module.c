#include "../node_modules.h"
#include "node_crypto_internal.h"

// Include all implementation files
#include "node_crypto_cipher.c"
#include "node_crypto_dh.c"
#include "node_crypto_hash.c"
#include "node_crypto_hmac.c"
#include "node_crypto_kdf.c"
#include "node_crypto_keyobject.c"
#include "node_crypto_random.c"
#include "node_crypto_sign.c"
#include "node_crypto_util.c"

//==============================================================================
// Module Registration and Exports
//==============================================================================

// CommonJS module export
JSValue JSRT_InitNodeCrypto(JSContext* ctx) {
  // Register Hash, Hmac, Cipher, Sign, Verify, ECDH, DH and KeyObject classes
  JSRuntime* rt = JS_GetRuntime(ctx);
  js_node_hash_init_class(rt);
  js_node_hmac_init_class(rt);
  js_node_cipher_init_class(rt);
  js_node_sign_init_class(rt);
  js_node_verify_init_class(rt);
  js_node_ecdh_init_class(rt);
  js_node_dh_init_class(rt);
  js_node_keyobject_init_class(rt);

  JSValue crypto_obj = JS_NewObject(ctx);

  // Add crypto functions
  JS_SetPropertyStr(ctx, crypto_obj, "createHash", JS_NewCFunction(ctx, js_crypto_create_hash, "createHash", 2));
  JS_SetPropertyStr(ctx, crypto_obj, "createHmac", JS_NewCFunction(ctx, js_crypto_create_hmac, "createHmac", 3));
  JS_SetPropertyStr(ctx, crypto_obj, "createCipheriv",
                    JS_NewCFunction(ctx, js_crypto_create_cipheriv, "createCipheriv", 4));
  JS_SetPropertyStr(ctx, crypto_obj, "createDecipheriv",
                    JS_NewCFunction(ctx, js_crypto_create_decipheriv, "createDecipheriv", 4));
  JS_SetPropertyStr(ctx, crypto_obj, "createSign", JS_NewCFunction(ctx, js_crypto_create_sign, "createSign", 2));
  JS_SetPropertyStr(ctx, crypto_obj, "createVerify", JS_NewCFunction(ctx, js_crypto_create_verify, "createVerify", 2));
  JS_SetPropertyStr(ctx, crypto_obj, "randomBytes", JS_NewCFunction(ctx, js_crypto_random_bytes, "randomBytes", 2));
  JS_SetPropertyStr(ctx, crypto_obj, "randomUUID", JS_NewCFunction(ctx, js_crypto_random_uuid, "randomUUID", 0));

  // Add KDF functions
  JS_SetPropertyStr(ctx, crypto_obj, "pbkdf2", JS_NewCFunction(ctx, js_crypto_pbkdf2, "pbkdf2", 6));
  JS_SetPropertyStr(ctx, crypto_obj, "pbkdf2Sync", JS_NewCFunction(ctx, js_crypto_pbkdf2_sync, "pbkdf2Sync", 5));
  JS_SetPropertyStr(ctx, crypto_obj, "hkdf", JS_NewCFunction(ctx, js_crypto_hkdf, "hkdf", 6));
  JS_SetPropertyStr(ctx, crypto_obj, "hkdfSync", JS_NewCFunction(ctx, js_crypto_hkdf_sync, "hkdfSync", 5));
  JS_SetPropertyStr(ctx, crypto_obj, "scrypt", JS_NewCFunction(ctx, js_crypto_scrypt, "scrypt", 5));
  JS_SetPropertyStr(ctx, crypto_obj, "scryptSync", JS_NewCFunction(ctx, js_crypto_scrypt_sync, "scryptSync", 4));

  // Add ECDH and DH functions
  JS_SetPropertyStr(ctx, crypto_obj, "createECDH", JS_NewCFunction(ctx, js_crypto_create_ecdh, "createECDH", 1));
  JS_SetPropertyStr(ctx, crypto_obj, "createDiffieHellman",
                    JS_NewCFunction(ctx, js_crypto_create_diffie_hellman, "createDiffieHellman", 2));

  // Add KeyObject factory functions
  JS_SetPropertyStr(ctx, crypto_obj, "createSecretKey",
                    JS_NewCFunction(ctx, js_crypto_create_secret_key, "createSecretKey", 2));
  JS_SetPropertyStr(ctx, crypto_obj, "createPublicKey",
                    JS_NewCFunction(ctx, js_crypto_create_public_key, "createPublicKey", 1));
  JS_SetPropertyStr(ctx, crypto_obj, "createPrivateKey",
                    JS_NewCFunction(ctx, js_crypto_create_private_key, "createPrivateKey", 1));

  // Add Key Generation functions
  JS_SetPropertyStr(ctx, crypto_obj, "generateKeyPairSync",
                    JS_NewCFunction(ctx, js_crypto_generate_keypair_sync, "generateKeyPairSync", 2));
  JS_SetPropertyStr(ctx, crypto_obj, "generateKeySync",
                    JS_NewCFunction(ctx, js_crypto_generate_key_sync, "generateKeySync", 2));

  // Add Utility functions
  // RSA public/private encrypt/decrypt (RSA-PKCS1-v1_5)
  JS_SetPropertyStr(ctx, crypto_obj, "publicEncrypt",
                    JS_NewCFunction(ctx, js_node_crypto_publicEncrypt, "publicEncrypt", 2));
  JS_SetPropertyStr(ctx, crypto_obj, "privateDecrypt",
                    JS_NewCFunction(ctx, js_node_crypto_privateDecrypt, "privateDecrypt", 2));
  JS_SetPropertyStr(ctx, crypto_obj, "privateEncrypt",
                    JS_NewCFunction(ctx, js_node_crypto_privateEncrypt, "privateEncrypt", 2));
  JS_SetPropertyStr(ctx, crypto_obj, "publicDecrypt",
                    JS_NewCFunction(ctx, js_node_crypto_publicDecrypt, "publicDecrypt", 2));

  // Top-level sign/verify/hash/randomFillSync (Node 18+/22)
  JS_SetPropertyStr(ctx, crypto_obj, "sign", JS_NewCFunction(ctx, js_node_crypto_sign, "sign", 3));
  JS_SetPropertyStr(ctx, crypto_obj, "verify", JS_NewCFunction(ctx, js_node_crypto_verify, "verify", 4));
  JS_SetPropertyStr(ctx, crypto_obj, "hash", JS_NewCFunction(ctx, js_node_crypto_hash, "hash", 2));
  JS_SetPropertyStr(ctx, crypto_obj, "randomFillSync",
                    JS_NewCFunction(ctx, js_node_crypto_randomFillSync, "randomFillSync", 1));

  JS_SetPropertyStr(ctx, crypto_obj, "timingSafeEqual",
                    JS_NewCFunction(ctx, js_crypto_timing_safe_equal, "timingSafeEqual", 2));
  JS_SetPropertyStr(ctx, crypto_obj, "randomInt", JS_NewCFunction(ctx, js_crypto_random_int, "randomInt", 3));
  JS_SetPropertyStr(ctx, crypto_obj, "getCiphers", JS_NewCFunction(ctx, js_crypto_get_ciphers, "getCiphers", 0));
  JS_SetPropertyStr(ctx, crypto_obj, "getHashes", JS_NewCFunction(ctx, js_crypto_get_hashes, "getHashes", 0));
  JS_SetPropertyStr(ctx, crypto_obj, "getCurves", JS_NewCFunction(ctx, js_crypto_get_curves, "getCurves", 0));

  // Add internal helper for KeyObject creation (used by factory functions)
  JSValue global_this = JS_GetGlobalObject(ctx);
  JS_SetPropertyStr(
      ctx, global_this, "__createKeyObjectFromCryptoKey",
      JS_NewCFunction(ctx, js_node_keyobject_from_cryptokey_wrapper, "__createKeyObjectFromCryptoKey", 1));
  JS_FreeValue(ctx, global_this);

  // Add constants
  JS_SetPropertyStr(ctx, crypto_obj, "constants", create_crypto_constants(ctx));

  // KeyObject class (Node: not directly constructible; exposed as function for type checks)
  JS_SetPropertyStr(ctx, crypto_obj, "KeyObject",
                    JS_NewCFunction(ctx, js_node_keyobject_from_cryptokey_wrapper, "KeyObject", 1));

  // Add webcrypto and subtle aliases (reference globalThis.crypto)
  JSValue global_obj = JS_GetGlobalObject(ctx);
  JSValue global_crypto = JS_GetPropertyStr(ctx, global_obj, "crypto");
  if (!JS_IsUndefined(global_crypto)) {
    JS_SetPropertyStr(ctx, crypto_obj, "webcrypto", JS_DupValue(ctx, global_crypto));
    JSValue subtle = JS_GetPropertyStr(ctx, global_crypto, "subtle");
    if (!JS_IsUndefined(subtle)) {
      JS_SetPropertyStr(ctx, crypto_obj, "subtle", subtle);
    }
    // Node v22 exposes crypto.getRandomValues() on the node:crypto module too.
    JSValue grv = JS_GetPropertyStr(ctx, global_crypto, "getRandomValues");
    if (JS_IsFunction(ctx, grv)) {
      JS_SetPropertyStr(ctx, crypto_obj, "getRandomValues", grv);
    } else {
      JS_FreeValue(ctx, grv);
    }
  }
  JS_FreeValue(ctx, global_crypto);
  JS_FreeValue(ctx, global_obj);

  // ---- Node 22 compatibility aliases (pure JS wrappers, no native malloc) ----
  // Class-style constructors (Hash/Hmac/...) are callable-in-Node aliases of the
  // create* factories; our create* are CFuncs (not `new`-able), so wrap them in a
  // JS function that forwards to the factory -> both `Hash(a)` and `new Hash(a)`
  // work. randomBytes aliases and FIPS/heap getters are added here too.
  {
    static const char ALIAS_JS[] =
      "(function(c){\n"
      "  function ctor(name, factory){ if(typeof c[name]!=='function') c[name]=function(){ return factory.apply(null, arguments); }; }\n"
      "  ctor('Hash', c.createHash); ctor('Hmac', c.createHmac);\n"
      "  ctor('Cipheriv', c.createCipheriv); ctor('Decipheriv', c.createDecipheriv);\n"
      "  ctor('Sign', c.createSign); ctor('Verify', c.createVerify);\n"
      "  if(typeof c.pseudoRandomBytes!=='function') c.pseudoRandomBytes=c.randomBytes;\n"
      "  if(typeof c.prng!=='function') c.prng=c.randomBytes;\n"
      "  if(typeof c.rng!=='function') c.rng=c.randomBytes;\n"
      "  if(typeof c.getFips!=='function') c.getFips=function(){return 0;};\n"
      "  if(typeof c.fips!=='number') c.fips=0;\n"
      "  if(typeof c.setFips!=='function') c.setFips=function(v){ if(v) throw new Error('FIPS mode not available'); return 0; };\n"
      "  if(typeof c.secureHeapUsed!=='function') c.secureHeapUsed=function(){return {total:0,used:0,utilization:0,min:0};};\n"
      "  if(typeof c.getCipherInfo!=='function') c.getCipherInfo=function(name,norm){\n"
      "    if(!name) return undefined;\n"
      "    var n=String(name).toLowerCase();\n"
      "    var key=22, iv=12, block=16;\n"
      "    if(n.indexOf('aes-128')===0) key=16; else if(n.indexOf('aes-256')===0) key=32; else if(n.indexOf('aes-192')===0) key=24;\n"
      "    if(n.indexOf('des-ede3')===0||n.indexOf('3des')===0){key=24;block=8;iv=8;}\n"
      "    else if(n.indexOf('des')===0){key=8;block=8;iv=8;}\n"
      "    else if(n.indexOf('chacha20')===0){key=32;iv=12;block=0;}\n"
      "    else if(n.indexOf('rc4')===0){iv=0;block=0;}\n"
      "    var mode='cbc'; if(n.indexOf('-gcm')>0)mode='gcm'; else if(n.indexOf('-ctr')>0)mode='ctr'; else if(n.indexOf('-ecb')>0)mode='ecb';\n"
      "    return {name:n,nid:0,blockSize:block,keyLength:key,ivLength:iv,mode:mode};\n"
      "  };\n"
      "  if(typeof c.randomFill!=='function') c.randomFill=function(buf,off,size,cb){\n"
      "    if(typeof off==='function'){cb=off;off=0;size=buf.length;}\n"
      "    else if(typeof size==='function'){cb=size;size=buf.length-off;}\n"
      "    if(typeof cb!=='function') cb=function(e,v){if(e)throw e;return v;};\n"
      "    try{ c.randomFillSync(buf,off||0,size); cb(null,buf); }catch(e){ cb(e); }\n"
      "    return buf;\n"
      "  };\n"
      "})";
    JSValue tmp = JS_Eval(ctx, ALIAS_JS, strlen(ALIAS_JS), "<crypto-alias>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsFunction(ctx, tmp)) {
      JSValue r = JS_Call(ctx, tmp, JS_UNDEFINED, 1, &crypto_obj);
      JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, tmp);
  }

  // Export as default export for CommonJS
  JS_SetPropertyStr(ctx, crypto_obj, "default", JS_DupValue(ctx, crypto_obj));

  return crypto_obj;
}

// ES Module initialization
int js_node_crypto_init(JSContext* ctx, JSModuleDef* m) {
  JSValue crypto_module = JSRT_InitNodeCrypto(ctx);

  // Export individual functions
  JS_SetModuleExport(ctx, m, "createHash", JS_GetPropertyStr(ctx, crypto_module, "createHash"));
  JS_SetModuleExport(ctx, m, "createHmac", JS_GetPropertyStr(ctx, crypto_module, "createHmac"));
  JS_SetModuleExport(ctx, m, "createCipheriv", JS_GetPropertyStr(ctx, crypto_module, "createCipheriv"));
  JS_SetModuleExport(ctx, m, "createDecipheriv", JS_GetPropertyStr(ctx, crypto_module, "createDecipheriv"));
  JS_SetModuleExport(ctx, m, "createSign", JS_GetPropertyStr(ctx, crypto_module, "createSign"));
  JS_SetModuleExport(ctx, m, "createVerify", JS_GetPropertyStr(ctx, crypto_module, "createVerify"));
  JS_SetModuleExport(ctx, m, "randomBytes", JS_GetPropertyStr(ctx, crypto_module, "randomBytes"));
  JS_SetModuleExport(ctx, m, "randomUUID", JS_GetPropertyStr(ctx, crypto_module, "randomUUID"));
  JS_SetModuleExport(ctx, m, "pbkdf2", JS_GetPropertyStr(ctx, crypto_module, "pbkdf2"));
  JS_SetModuleExport(ctx, m, "pbkdf2Sync", JS_GetPropertyStr(ctx, crypto_module, "pbkdf2Sync"));
  JS_SetModuleExport(ctx, m, "hkdf", JS_GetPropertyStr(ctx, crypto_module, "hkdf"));
  JS_SetModuleExport(ctx, m, "hkdfSync", JS_GetPropertyStr(ctx, crypto_module, "hkdfSync"));
  JS_SetModuleExport(ctx, m, "scrypt", JS_GetPropertyStr(ctx, crypto_module, "scrypt"));
  JS_SetModuleExport(ctx, m, "scryptSync", JS_GetPropertyStr(ctx, crypto_module, "scryptSync"));
  JS_SetModuleExport(ctx, m, "createECDH", JS_GetPropertyStr(ctx, crypto_module, "createECDH"));
  JS_SetModuleExport(ctx, m, "createDiffieHellman", JS_GetPropertyStr(ctx, crypto_module, "createDiffieHellman"));
  JS_SetModuleExport(ctx, m, "createSecretKey", JS_GetPropertyStr(ctx, crypto_module, "createSecretKey"));
  JS_SetModuleExport(ctx, m, "createPublicKey", JS_GetPropertyStr(ctx, crypto_module, "createPublicKey"));
  JS_SetModuleExport(ctx, m, "createPrivateKey", JS_GetPropertyStr(ctx, crypto_module, "createPrivateKey"));
  JS_SetModuleExport(ctx, m, "generateKeyPairSync", JS_GetPropertyStr(ctx, crypto_module, "generateKeyPairSync"));
  JS_SetModuleExport(ctx, m, "generateKeySync", JS_GetPropertyStr(ctx, crypto_module, "generateKeySync"));
  JS_SetModuleExport(ctx, m, "timingSafeEqual", JS_GetPropertyStr(ctx, crypto_module, "timingSafeEqual"));
  JS_SetModuleExport(ctx, m, "randomInt", JS_GetPropertyStr(ctx, crypto_module, "randomInt"));
  JS_SetModuleExport(ctx, m, "getCiphers", JS_GetPropertyStr(ctx, crypto_module, "getCiphers"));
  JS_SetModuleExport(ctx, m, "getHashes", JS_GetPropertyStr(ctx, crypto_module, "getHashes"));
  JS_SetModuleExport(ctx, m, "getCurves", JS_GetPropertyStr(ctx, crypto_module, "getCurves"));
  JS_SetModuleExport(ctx, m, "constants", JS_GetPropertyStr(ctx, crypto_module, "constants"));
  JS_SetModuleExport(ctx, m, "webcrypto", JS_GetPropertyStr(ctx, crypto_module, "webcrypto"));
  JS_SetModuleExport(ctx, m, "subtle", JS_GetPropertyStr(ctx, crypto_module, "subtle"));
  JS_SetModuleExport(ctx, m, "Hash", JS_GetPropertyStr(ctx, crypto_module, "Hash"));
  JS_SetModuleExport(ctx, m, "Hmac", JS_GetPropertyStr(ctx, crypto_module, "Hmac"));
  JS_SetModuleExport(ctx, m, "Cipheriv", JS_GetPropertyStr(ctx, crypto_module, "Cipheriv"));
  JS_SetModuleExport(ctx, m, "Decipheriv", JS_GetPropertyStr(ctx, crypto_module, "Decipheriv"));
  JS_SetModuleExport(ctx, m, "Sign", JS_GetPropertyStr(ctx, crypto_module, "Sign"));
  JS_SetModuleExport(ctx, m, "Verify", JS_GetPropertyStr(ctx, crypto_module, "Verify"));
  JS_SetModuleExport(ctx, m, "pseudoRandomBytes", JS_GetPropertyStr(ctx, crypto_module, "pseudoRandomBytes"));
  JS_SetModuleExport(ctx, m, "prng", JS_GetPropertyStr(ctx, crypto_module, "prng"));
  JS_SetModuleExport(ctx, m, "rng", JS_GetPropertyStr(ctx, crypto_module, "rng"));
  JS_SetModuleExport(ctx, m, "getFips", JS_GetPropertyStr(ctx, crypto_module, "getFips"));
  JS_SetModuleExport(ctx, m, "getCipherInfo", JS_GetPropertyStr(ctx, crypto_module, "getCipherInfo"));
  JS_SetModuleExport(ctx, m, "randomFill", JS_GetPropertyStr(ctx, crypto_module, "randomFill"));

  // Also export the whole module as default
  JS_SetModuleExport(ctx, m, "default", crypto_module);

  return 0;
}
