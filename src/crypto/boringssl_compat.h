#ifndef __JSRT_BORINGSSL_COMPAT_H__
#define __JSRT_BORINGSSL_COMPAT_H__

/*
 * BoringSSL compatibility layer for OpenSSL APIs used by jsrt.
 *
 * BoringSSL removed the generic EVP_PKEY_CTX_ctrl() function and replaced
 * it with specific typed setter functions (e.g. EVP_PKEY_CTX_set_rsa_padding).
 * This header provides a wrapper that dispatches to the specific functions
 * based on the keytype and cmd parameters, allowing existing code that uses
 * the OpenSSL EVP_PKEY_CTX_ctrl interface to work with BoringSSL.
 *
 * Only enabled when OPENSSL_IS_BORINGSSL is defined (by BoringSSL's base.h).
 */

#include <openssl/evp.h>

#ifdef OPENSSL_IS_BORINGSSL

/* Control constants used by the project (matching OpenSSL values). */
#define JSRT_EVP_PKEY_ALG_CTRL 0x1000
#define JSRT_EVP_PKEY_CTRL_RSA_KEYGEN_BITS (JSRT_EVP_PKEY_ALG_CTRL + 3)
#define JSRT_EVP_PKEY_CTRL_RSA_PADDING_ALT 4097
#define JSRT_EVP_PKEY_CTRL_RSA_PADDING -4
#define JSRT_EVP_PKEY_CTRL_RSA_OAEP_MD -5
#define JSRT_EVP_PKEY_CTRL_RSA_PSS_SALTLEN 4098
#define JSRT_EVP_PKEY_CTRL_MD 1
#define JSRT_EVP_PKEY_CTRL_EC_PARAMGEN_CURVE_NID (JSRT_EVP_PKEY_ALG_CTRL + 1)

/*
 * jsrt_EVP_PKEY_CTX_ctrl - BoringSSL wrapper for OpenSSL's EVP_PKEY_CTX_ctrl.
 *
 * Dispatches to BoringSSL's specific setter functions based on keytype/cmd.
 * Returns 1 on success (matching OpenSSL convention), -1 on unsupported,
 * -2 on error (matching OpenSSL's EVP_PKEY_CTX_ctrl return convention).
 */
int jsrt_EVP_PKEY_CTX_ctrl(EVP_PKEY_CTX* ctx, int keytype, int optype,
                           int cmd, int p1, void* p2);

/*
 * jsrt_EVP_PKEY_CTX_ctrl_str - BoringSSL stub for string-based ctrl.
 * Returns -1 (not supported in BoringSSL).
 */
int jsrt_EVP_PKEY_CTX_ctrl_str(EVP_PKEY_CTX* ctx, const char* type,
                                const char* value);

#endif /* OPENSSL_IS_BORINGSSL */

#endif /* __JSRT_BORINGSSL_COMPAT_H__ */
