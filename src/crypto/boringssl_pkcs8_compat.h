/*
 * boringssl_pkcs8_compat.h - RFC 8017 params-NULL tolerance for BoringSSL
 * PKCS#8 import (Android bionic builds).
 *
 * BoringSSL's rsa_priv_decode() rejects a PKCS#8 PrivateKeyInfo whose
 * AlgorithmIdentifier omits the (optional per RFC 8017 A.1) NULL parameters
 * (EVP_R_DECODE_ERROR: "params have type NULL"). glibc OpenSSL and Node.js
 * accept both forms, and keys encoded by some Java/.NET/Node toolchains omit
 * the NULL. jsrt sees this in the field as:
 *   DataError: Failed to parse PKCS8 private key   (EVP_PKCS82PKEY -> NULL)
 *   TypeError: Invalid RSA key data                (privateEncrypt fallback)
 *
 * This header provides jsrt_EVP_PKCS82PKEY(): try the native BoringSSL
 * EVP_PKCS82PKEY first (handles every standard form), then, only for
 * rsaEncryption keys whose AlgorithmIdentifier lacks parameters, re-encode
 * the PrivateKeyInfo with an explicit NULL params and retry.
 *
 * Only enabled when OPENSSL_IS_BORINGSSL is defined (BoringSSL's base.h).
 */

#ifndef __JSRT_BORINGSSL_PKCS8_COMPAT_H__
#define __JSRT_BORINGSSL_PKCS8_COMPAT_H__

#include <openssl/evp.h>

#ifdef OPENSSL_IS_BORINGSSL

#include <stddef.h>
#include <stdint.h>

/*
 * jsrt_EVP_PKCS82PKEY - BoringSSL-tolerant EVP_PKCS82PKEY. Tries the native
 * BoringSSL path first (covers every RFC-conforming key), then repairs the
 * two strictness gaps field keys hit and re-imports through native
 * BoringSSL, so every other RSA_check_key invariant still holds:
 *  1. rsaEncryption AlgorithmIdentifier without the (RFC 8017 A.1 OPTIONAL)
 *     NULL parameters, which BoringSSL's rsa_priv_decode() rejects.
 *  2. A corrupted CRT coefficient iqmp: BoringSSL enforces RSA_check_key()
 *     while parsing (RSA_R_CRT_VALUES_INCORRECT) while glibc OpenSSL and
 *     Node.js accept such keys and only lose the CRT fast path. iqmp is
 *     recomputed as q^-1 mod p before the retry.
 */
EVP_PKEY* jsrt_EVP_PKCS82PKEY(const PKCS8_PRIV_KEY_INFO* p8);

#endif /* OPENSSL_IS_BORINGSSL */

#endif /* __JSRT_BORINGSSL_PKCS8_COMPAT_H__ */
