// Unified crypto setup — static OpenSSL linking only (no runtime dlopen/dlsym)
#include "../util/debug.h"
#include "crypto.h"

#include <openssl/opensslv.h>
#include <openssl/rand.h>

// External functions from other crypto modules
extern JSValue JSRT_CreateSubtleCrypto(JSContext* ctx);
extern void JSRT_SetupSubtleCrypto(JSRT_Runtime* rt);

// OpenSSL version string
static char* openssl_version = NULL;

// Initialize OpenSSL (static linking — always available)
static bool load_openssl(void) {
  if (openssl_version == NULL) {
    openssl_version = strdup(OPENSSL_VERSION_TEXT);
    JSRT_Debug("JSRT_Crypto: OpenSSL version (static): %s", openssl_version);
  }
  return true;
}

// Get OpenSSL version for process.versions.openssl
const char* JSRT_GetOpenSSLVersion() {
  if (openssl_version != NULL) {
    return openssl_version;
  }
  return OPENSSL_VERSION_TEXT;
}

// Main crypto setup function
void JSRT_RuntimeSetupStdCrypto(JSRT_Runtime* rt) {
  bool openssl_loaded = load_openssl();

  if (!openssl_loaded) {
    JSRT_Debug("JSRT_RuntimeSetupStdCrypto: OpenSSL not available, crypto API not registered");
    return;
  }

  // Create crypto object
  JSValue crypto_obj = JS_NewObject(rt->ctx);

  // crypto.getRandomValues() - using unified implementation
  JS_SetPropertyStr(rt->ctx, crypto_obj, "getRandomValues",
                    JS_NewCFunction(rt->ctx, jsrt_crypto_getRandomValues, "getRandomValues", 1));

  // crypto.randomUUID() - using unified implementation
  JS_SetPropertyStr(rt->ctx, crypto_obj, "randomUUID",
                    JS_NewCFunction(rt->ctx, jsrt_crypto_randomUUID, "randomUUID", 0));

  // crypto.subtle (SubtleCrypto API)
  JSValue subtle_obj = JSRT_CreateSubtleCrypto(rt->ctx);
  JS_SetPropertyStr(rt->ctx, crypto_obj, "subtle", subtle_obj);

  // Register crypto object to globalThis
  JS_SetPropertyStr(rt->ctx, rt->global, "crypto", crypto_obj);

  // Initialize SubtleCrypto (handles platform-specific setup)
  JSRT_SetupSubtleCrypto(rt);

  JSRT_Debug("JSRT_RuntimeSetupStdCrypto: initialized WebCrypto API with OpenSSL support");
}
