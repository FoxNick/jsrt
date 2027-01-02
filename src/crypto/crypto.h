#ifndef __JSRT_STD_CRYPTO_H__
#define __JSRT_STD_CRYPTO_H__

#include <quickjs.h>

#include "../runtime.h"

void JSRT_RuntimeSetupStdCrypto(JSRT_Runtime* rt);
const char* JSRT_GetOpenSSLVersion();

// Unified crypto functions (always statically linked)
JSValue jsrt_crypto_getRandomValues(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
JSValue jsrt_crypto_randomUUID(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

// ============================================================================
// Static OpenSSL linking — no runtime dlopen/dlsym.
// OpenSSL function pointers are resolved at compile time via direct assignment.
// ============================================================================

// Stub handle: non-NULL so legacy `if (openssl_handle)` checks pass.
// Never used for actual dlsym — JSRT_DLSYM routes through the helper below.
#define openssl_handle ((void*)1)

#include <string.h>
#include <openssl/ssl.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/crypto.h>
#include <openssl/rsa.h>
#include <openssl/ec.h>
#include <openssl/bn.h>
#include <openssl/x509.h>
#include <openssl/pem.h>
#include <openssl/asn1.h>
#include <openssl/pkcs12.h>
#include <openssl/err.h>
/* BoringSSL compatibility: provide EVP_PKEY_CTX_ctrl wrapper */
#ifdef OPENSSL_IS_BORINGSSL
#include "boringssl_compat.h"
#include "boringssl_pkcs8_compat.h"
#endif

// Suppress deprecation warnings for RSA_* and EC_KEY_* (OpenSSL 3.0+)
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif

// Wrapper for OPENSSL_free (macro in OpenSSL 3.x, not a function symbol)
static inline void jsrt_static_openssl_free(void* ptr) {
  OPENSSL_free(ptr);
}

// Static-mode dlsym replacement: maps function name strings to actual
// function pointers. This avoids calling dlsym() which is unsafe with
// the stub handle and unnecessary in static-link builds.
static inline void* jsrt_static_openssl_dlsym(const char* name) {
  if (!name) return NULL;
  /* EVP_PKEY */
  if (strcmp(name, "EVP_PKEY_new") == 0) return (void*)EVP_PKEY_new;
  if (strcmp(name, "EVP_PKEY_free") == 0) return (void*)EVP_PKEY_free;
  if (strcmp(name, "EVP_PKEY_assign") == 0) return (void*)EVP_PKEY_assign;
  if (strcmp(name, "EVP_PKEY_set1_EC_KEY") == 0) return (void*)EVP_PKEY_set1_EC_KEY;
  if (strcmp(name, "EVP_PKEY2PKCS8") == 0) return (void*)EVP_PKEY2PKCS8;
#ifdef OPENSSL_IS_BORINGSSL
  /* BoringSSL is stricter than OpenSSL in two ways that field keys hit:
   * rsaEncryption AlgorithmIdentifier with omitted NULL parameters, and
   * RSA_check_key() enforcement (corrupted CRT iqmp). Route through a
   * tolerant wrapper that repairs these forms and retries. */
  if (strcmp(name, "EVP_PKCS82PKEY") == 0) return (void*)jsrt_EVP_PKCS82PKEY;
#else
  if (strcmp(name, "EVP_PKCS82PKEY") == 0) return (void*)EVP_PKCS82PKEY;
#endif
  /* EVP_PKEY_CTX */
  if (strcmp(name, "EVP_PKEY_CTX_new_id") == 0) return (void*)EVP_PKEY_CTX_new_id;
  if (strcmp(name, "EVP_PKEY_CTX_new") == 0) return (void*)EVP_PKEY_CTX_new;
  if (strcmp(name, "EVP_PKEY_CTX_free") == 0) return (void*)EVP_PKEY_CTX_free;
#ifdef OPENSSL_IS_BORINGSSL
  /* BoringSSL: use wrapper functions that dispatch to specific setters */
  if (strcmp(name, "EVP_PKEY_CTX_ctrl") == 0) return (void*)jsrt_EVP_PKEY_CTX_ctrl;
  if (strcmp(name, "EVP_PKEY_CTX_ctrl_str") == 0) return (void*)jsrt_EVP_PKEY_CTX_ctrl_str;
#else
  if (strcmp(name, "EVP_PKEY_CTX_ctrl") == 0) return (void*)EVP_PKEY_CTX_ctrl;
  if (strcmp(name, "EVP_PKEY_CTX_ctrl_str") == 0) return (void*)EVP_PKEY_CTX_ctrl_str;
#endif
  if (strcmp(name, "EVP_PKEY_keygen_init") == 0) return (void*)EVP_PKEY_keygen_init;
  if (strcmp(name, "EVP_PKEY_keygen") == 0) return (void*)EVP_PKEY_keygen;
  if (strcmp(name, "EVP_PKEY_paramgen_init") == 0) return (void*)EVP_PKEY_paramgen_init;
  if (strcmp(name, "EVP_PKEY_paramgen") == 0) return (void*)EVP_PKEY_paramgen;
  if (strcmp(name, "EVP_PKEY_encrypt_init") == 0) return (void*)EVP_PKEY_encrypt_init;
  if (strcmp(name, "EVP_PKEY_encrypt") == 0) return (void*)EVP_PKEY_encrypt;
  if (strcmp(name, "EVP_PKEY_decrypt_init") == 0) return (void*)EVP_PKEY_decrypt_init;
  if (strcmp(name, "EVP_PKEY_decrypt") == 0) return (void*)EVP_PKEY_decrypt;
  if (strcmp(name, "EVP_PKEY_sign_init") == 0) return (void*)EVP_PKEY_sign_init;
  if (strcmp(name, "EVP_PKEY_sign") == 0) return (void*)EVP_PKEY_sign;
  if (strcmp(name, "EVP_PKEY_verify_init") == 0) return (void*)EVP_PKEY_verify_init;
  if (strcmp(name, "EVP_PKEY_verify") == 0) return (void*)EVP_PKEY_verify;
  if (strcmp(name, "EVP_PKEY_derive_init") == 0) return (void*)EVP_PKEY_derive_init;
  if (strcmp(name, "EVP_PKEY_derive_set_peer") == 0) return (void*)EVP_PKEY_derive_set_peer;
  if (strcmp(name, "EVP_PKEY_derive") == 0) return (void*)EVP_PKEY_derive;
  /* d2i / i2d */
  if (strcmp(name, "ERR_clear_error") == 0) return (void*)ERR_clear_error;
  if (strcmp(name, "d2i_PUBKEY") == 0) return (void*)d2i_PUBKEY;
  if (strcmp(name, "i2d_PUBKEY") == 0) return (void*)i2d_PUBKEY;
  if (strcmp(name, "d2i_PrivateKey") == 0) return (void*)d2i_PrivateKey;
  if (strcmp(name, "i2d_PrivateKey") == 0) return (void*)i2d_PrivateKey;
  if (strcmp(name, "d2i_AutoPrivateKey") == 0) return (void*)d2i_AutoPrivateKey;
  if (strcmp(name, "d2i_RSAPublicKey") == 0) return (void*)d2i_RSAPublicKey;
  if (strcmp(name, "i2d_RSAPublicKey") == 0) return (void*)i2d_RSAPublicKey;
  if (strcmp(name, "d2i_PKCS8_PRIV_KEY_INFO") == 0) return (void*)d2i_PKCS8_PRIV_KEY_INFO;
  if (strcmp(name, "i2d_PKCS8_PRIV_KEY_INFO") == 0) return (void*)i2d_PKCS8_PRIV_KEY_INFO;
  if (strcmp(name, "PKCS8_PRIV_KEY_INFO_free") == 0) return (void*)PKCS8_PRIV_KEY_INFO_free;
  /* Key size helpers (modulusLength for KeyObject.asymmetricKeyDetails) */
#if defined(OPENSSL_IS_BORINGSSL)
  if (strcmp(name, "EVP_PKEY_bits") == 0) return (void*)EVP_PKEY_bits;
  if (strcmp(name, "EVP_PKEY_id") == 0) return (void*)EVP_PKEY_id;
#else
  if (strcmp(name, "EVP_PKEY_bits") == 0) return (void*)EVP_PKEY_get_bits;
  if (strcmp(name, "EVP_PKEY_id") == 0) return (void*)EVP_PKEY_get_id;
#endif
  if (strcmp(name, "EVP_PKEY_size") == 0) return (void*)EVP_PKEY_size;
  if (strcmp(name, "EVP_PKEY_get0_RSA") == 0) return (void*)EVP_PKEY_get0_RSA;
  /* EVP digest */
  if (strcmp(name, "EVP_DigestInit_ex") == 0) return (void*)EVP_DigestInit_ex;
  if (strcmp(name, "EVP_DigestUpdate") == 0) return (void*)EVP_DigestUpdate;
  if (strcmp(name, "EVP_DigestFinal_ex") == 0) return (void*)EVP_DigestFinal_ex;
  if (strcmp(name, "EVP_DigestSignInit") == 0) return (void*)EVP_DigestSignInit;
  if (strcmp(name, "EVP_DigestSign") == 0) return (void*)EVP_DigestSign;
  if (strcmp(name, "EVP_DigestVerifyInit") == 0) return (void*)EVP_DigestVerifyInit;
  if (strcmp(name, "EVP_DigestVerify") == 0) return (void*)EVP_DigestVerify;
  if (strcmp(name, "EVP_MD_CTX_new") == 0) return (void*)EVP_MD_CTX_new;
  if (strcmp(name, "EVP_MD_CTX_free") == 0) return (void*)EVP_MD_CTX_free;
  if (strcmp(name, "EVP_get_digestbyname") == 0) return (void*)EVP_get_digestbyname;
  if (strcmp(name, "EVP_sha1") == 0) return (void*)EVP_sha1;
  if (strcmp(name, "EVP_sha256") == 0) return (void*)EVP_sha256;
  if (strcmp(name, "EVP_sha384") == 0) return (void*)EVP_sha384;
  if (strcmp(name, "EVP_sha512") == 0) return (void*)EVP_sha512;
  /* EVP cipher */
  if (strcmp(name, "EVP_aes_128_cbc") == 0) return (void*)EVP_aes_128_cbc;
  if (strcmp(name, "EVP_aes_192_cbc") == 0) return (void*)EVP_aes_192_cbc;
  if (strcmp(name, "EVP_aes_256_cbc") == 0) return (void*)EVP_aes_256_cbc;
  if (strcmp(name, "EVP_aes_128_gcm") == 0) return (void*)EVP_aes_128_gcm;
  if (strcmp(name, "EVP_aes_192_gcm") == 0) return (void*)EVP_aes_192_gcm;
  if (strcmp(name, "EVP_aes_256_gcm") == 0) return (void*)EVP_aes_256_gcm;
  if (strcmp(name, "EVP_aes_128_ctr") == 0) return (void*)EVP_aes_128_ctr;
  if (strcmp(name, "EVP_aes_192_ctr") == 0) return (void*)EVP_aes_192_ctr;
  if (strcmp(name, "EVP_aes_256_ctr") == 0) return (void*)EVP_aes_256_ctr;
  if (strcmp(name, "EVP_aes_128_ecb") == 0) return (void*)EVP_aes_128_ecb;
  if (strcmp(name, "EVP_aes_192_ecb") == 0) return (void*)EVP_aes_192_ecb;
  if (strcmp(name, "EVP_aes_256_ecb") == 0) return (void*)EVP_aes_256_ecb;
  if (strcmp(name, "EVP_CIPHER_CTX_new") == 0) return (void*)EVP_CIPHER_CTX_new;
  if (strcmp(name, "EVP_CIPHER_CTX_free") == 0) return (void*)EVP_CIPHER_CTX_free;
  if (strcmp(name, "EVP_CIPHER_CTX_ctrl") == 0) return (void*)EVP_CIPHER_CTX_ctrl;
  if (strcmp(name, "EVP_CIPHER_CTX_set_padding") == 0) return (void*)EVP_CIPHER_CTX_set_padding;
  if (strcmp(name, "EVP_EncryptInit_ex") == 0) return (void*)EVP_EncryptInit_ex;
  if (strcmp(name, "EVP_EncryptUpdate") == 0) return (void*)EVP_EncryptUpdate;
  if (strcmp(name, "EVP_EncryptFinal_ex") == 0) return (void*)EVP_EncryptFinal_ex;
  if (strcmp(name, "EVP_DecryptInit_ex") == 0) return (void*)EVP_DecryptInit_ex;
  if (strcmp(name, "EVP_DecryptUpdate") == 0) return (void*)EVP_DecryptUpdate;
  if (strcmp(name, "EVP_DecryptFinal_ex") == 0) return (void*)EVP_DecryptFinal_ex;
  /* RSA (deprecated in 3.0 but available) */
  if (strcmp(name, "RSA_new") == 0) return (void*)RSA_new;
  if (strcmp(name, "RSA_free") == 0) return (void*)RSA_free;
  if (strcmp(name, "RSA_set0_key") == 0) return (void*)RSA_set0_key;
  /* Raw RSA operations (privateEncrypt / publicDecrypt) */
  if (strcmp(name, "EVP_PKEY_get1_RSA") == 0) return (void*)EVP_PKEY_get1_RSA;
  if (strcmp(name, "RSA_private_encrypt") == 0) return (void*)RSA_private_encrypt;
  if (strcmp(name, "RSA_public_decrypt") == 0) return (void*)RSA_public_decrypt;
  if (strcmp(name, "RSA_private_decrypt") == 0) return (void*)RSA_private_decrypt;
  if (strcmp(name, "RSA_public_encrypt") == 0) return (void*)RSA_public_encrypt;
  if (strcmp(name, "RSA_size") == 0) return (void*)RSA_size;
  /* EC_KEY (deprecated in 3.0 but available) */
  if (strcmp(name, "EC_KEY_new_by_curve_name") == 0) return (void*)EC_KEY_new_by_curve_name;
  if (strcmp(name, "EC_KEY_free") == 0) return (void*)EC_KEY_free;
  if (strcmp(name, "EC_KEY_set_public_key_affine_coordinates") == 0) return (void*)EC_KEY_set_public_key_affine_coordinates;
  /* BN */
  if (strcmp(name, "BN_bin2bn") == 0) return (void*)BN_bin2bn;
  if (strcmp(name, "BN_free") == 0) return (void*)BN_free;
  if (strcmp(name, "BN_new") == 0) return (void*)BN_new;
  if (strcmp(name, "BN_dup") == 0) return (void*)BN_dup;
  if (strcmp(name, "BN_CTX_new") == 0) return (void*)BN_CTX_new;
  if (strcmp(name, "BN_CTX_free") == 0) return (void*)BN_CTX_free;
  if (strcmp(name, "BN_mod_inverse") == 0) return (void*)BN_mod_inverse;
  /* SSL functions */
  if (strcmp(name, "TLS_client_method") == 0) return (void*)TLS_client_method;
  if (strcmp(name, "TLS_server_method") == 0) return (void*)TLS_server_method;
  if (strcmp(name, "SSL_CTX_new") == 0) return (void*)SSL_CTX_new;
  if (strcmp(name, "SSL_CTX_free") == 0) return (void*)SSL_CTX_free;
  if (strcmp(name, "SSL_new") == 0) return (void*)SSL_new;
  if (strcmp(name, "SSL_free") == 0) return (void*)SSL_free;
  if (strcmp(name, "SSL_set_fd") == 0) return (void*)SSL_set_fd;
  if (strcmp(name, "SSL_accept") == 0) return (void*)SSL_accept;
  if (strcmp(name, "SSL_connect") == 0) return (void*)SSL_connect;
  if (strcmp(name, "SSL_read") == 0) return (void*)SSL_read;
  if (strcmp(name, "SSL_write") == 0) return (void*)SSL_write;
  if (strcmp(name, "SSL_shutdown") == 0) return (void*)SSL_shutdown;
  if (strcmp(name, "SSL_get_error") == 0) return (void*)SSL_get_error;
  if (strcmp(name, "SSL_CTX_set_verify") == 0) return (void*)SSL_CTX_set_verify;
  if (strcmp(name, "SSL_CTX_set_default_verify_paths") == 0) return (void*)SSL_CTX_set_default_verify_paths;
#ifndef OPENSSL_IS_BORINGSSL
  /* SSL_CTX_ctrl and SSL_ctrl are deprecated in BoringSSL.
   * Use the specific wrapper functions directly instead. */
  if (strcmp(name, "SSL_CTX_ctrl") == 0) return (void*)SSL_CTX_ctrl;
  if (strcmp(name, "SSL_ctrl") == 0) return (void*)SSL_ctrl;
#endif
  if (strcmp(name, "SSL_CTX_use_certificate_file") == 0) return (void*)SSL_CTX_use_certificate_file;
  if (strcmp(name, "SSL_CTX_use_PrivateKey_file") == 0) return (void*)SSL_CTX_use_PrivateKey_file;
  if (strcmp(name, "SSL_CTX_check_private_key") == 0) return (void*)SSL_CTX_check_private_key;
  if (strcmp(name, "SSL_CTX_use_certificate_chain_file") == 0) return (void*)SSL_CTX_use_certificate_chain_file;
  if (strcmp(name, "SSL_CTX_use_certificate") == 0) return (void*)SSL_CTX_use_certificate;
  if (strcmp(name, "SSL_CTX_use_PrivateKey") == 0) return (void*)SSL_CTX_use_PrivateKey;
  if (strcmp(name, "BIO_new_mem_buf") == 0) return (void*)BIO_new_mem_buf;
  if (strcmp(name, "PEM_read_bio_X509") == 0) return (void*)PEM_read_bio_X509;
  if (strcmp(name, "PEM_read_bio_PrivateKey") == 0) return (void*)PEM_read_bio_PrivateKey;
  if (strcmp(name, "BIO_free") == 0) return (void*)BIO_free;
  /* HMAC */
  if (strcmp(name, "HMAC") == 0) return (void*)HMAC;
  /* KDF */
  if (strcmp(name, "PKCS5_PBKDF2_HMAC") == 0) return (void*)PKCS5_PBKDF2_HMAC;
  /* EVP_sha224 */
  if (strcmp(name, "EVP_sha224") == 0) return (void*)EVP_sha224;
  /* EVP_md5 */
  if (strcmp(name, "EVP_md5") == 0) return (void*)EVP_md5;
  /* EVP_MD_size */
  if (strcmp(name, "EVP_MD_size") == 0) return (void*)EVP_MD_size;
  /* Misc */
  if (strcmp(name, "OPENSSL_free") == 0) return (void*)jsrt_static_openssl_free;
  if (strcmp(name, "RAND_bytes") == 0) return (void*)RAND_bytes;
  return NULL;
}

#ifdef __clang__
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

// JSRT_DLSYM routes through the static helper — no real dlsym call.
#define JSRT_DLSYM(handle, name) jsrt_static_openssl_dlsym(name)

#endif
