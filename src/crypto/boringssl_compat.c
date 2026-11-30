/*
 * boringssl_compat.c - BoringSSL compatibility wrapper for OpenSSL EVP_PKEY_CTX_ctrl.
 *
 * BoringSSL removed the generic EVP_PKEY_CTX_ctrl() in favor of specific
 * typed setter functions. This wrapper dispatches based on keytype/cmd to
 * the appropriate BoringSSL function, allowing existing OpenSSL code to
 * compile and work correctly with BoringSSL.
 */

#include "boringssl_compat.h"

#ifdef OPENSSL_IS_BORINGSSL

#include <openssl/evp.h>
#include <openssl/rsa.h>

/* OpenSSL key type constants (not all defined in BoringSSL headers) */
#define JSRT_EVP_PKEY_RSA 6
#define JSRT_EVP_PKEY_EC  408

int jsrt_EVP_PKEY_CTX_ctrl(EVP_PKEY_CTX* ctx, int keytype, int optype,
                           int cmd, int p1, void* p2) {
  if (ctx == NULL) {
    return -1;
  }

  /* RSA controls */
  if (keytype == JSRT_EVP_PKEY_RSA || keytype == -1) {
    switch (cmd) {
      case JSRT_EVP_PKEY_CTRL_RSA_KEYGEN_BITS:
        /* p1 = key size in bits */
        return EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, p1);

      case JSRT_EVP_PKEY_CTRL_RSA_PADDING_ALT:
      case JSRT_EVP_PKEY_CTRL_RSA_PADDING:
        /* p1 = padding mode (RSA_PKCS1_PADDING, RSA_PKCS1_OAEP_PADDING, RSA_PKCS1_PSS_PADDING, etc.) */
        return EVP_PKEY_CTX_set_rsa_padding(ctx, p1);

      case JSRT_EVP_PKEY_CTRL_RSA_OAEP_MD:
        /* p2 = EVP_MD* for OAEP digest */
        return EVP_PKEY_CTX_set_rsa_oaep_md(ctx, (const EVP_MD*)p2);

      case JSRT_EVP_PKEY_CTRL_RSA_PSS_SALTLEN:
        /* p1 = salt length */
        return EVP_PKEY_CTX_set_rsa_pss_saltlen(ctx, p1);

      case JSRT_EVP_PKEY_CTRL_MD:
        /* p2 = EVP_MD* for signature digest */
        return EVP_PKEY_CTX_set_signature_md(ctx, (const EVP_MD*)p2);

      default:
        /* Try MGF1 MD: OpenSSL uses EVP_PKEY_ALG_CTRL + 5 = 0x1005 */
        if (cmd == (JSRT_EVP_PKEY_ALG_CTRL + 5)) {
          return EVP_PKEY_CTX_set_rsa_mgf1_md(ctx, (const EVP_MD*)p2);
        }
        break;
    }
  }

  /* EC controls */
  if (keytype == JSRT_EVP_PKEY_EC) {
    switch (cmd) {
      case JSRT_EVP_PKEY_CTRL_EC_PARAMGEN_CURVE_NID:
        /* BoringSSL doesn't support setting curve via ctrl on PKEY_CTX.
         * Return -1 to indicate not supported; callers should use
         * EC_KEY_new_by_curve_name + EVP_PKEY_assign instead. */
        return -1;

      case JSRT_EVP_PKEY_CTRL_MD:
        return EVP_PKEY_CTX_set_signature_md(ctx, (const EVP_MD*)p2);

      default:
        break;
    }
  }

  /* Generic controls (keytype == -1 means "any") */
  if (keytype == -1) {
    if (cmd == JSRT_EVP_PKEY_CTRL_MD) {
      return EVP_PKEY_CTX_set_signature_md(ctx, (const EVP_MD*)p2);
    }
  }

  /* Unsupported control */
  return -1;
}

int jsrt_EVP_PKEY_CTX_ctrl_str(EVP_PKEY_CTX* ctx, const char* type,
                                const char* value) {
  /* String-based ctrl is not supported in BoringSSL.
   * Return -1 to indicate not supported. */
  (void)ctx;
  (void)type;
  (void)value;
  return -1;
}

#endif /* OPENSSL_IS_BORINGSSL */
