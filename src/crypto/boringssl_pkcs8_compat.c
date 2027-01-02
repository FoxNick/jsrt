/*
 * boringssl_pkcs8_compat.c - RFC 8017 tolerance for BoringSSL PKCS#8 import
 * (Android bionic builds). See boringssl_pkcs8_compat.h.
 */

#include "boringssl_pkcs8_compat.h"

#ifdef OPENSSL_IS_BORINGSSL

#include <openssl/asn1.h>
#include <openssl/bn.h>
#include <openssl/err.h>
#include <openssl/mem.h>
#include <openssl/x509.h>
#include <string.h>

/* rsaEncryption OID content (1.2.840.113549.1.1.1) */
static const uint8_t kRsaOidContent[9] = {0x2a, 0x86, 0x48, 0x86, 0xf7,
                                          0x0d, 0x01, 0x01, 0x01};

typedef struct {
  uint8_t tag;
  size_t hdr_off;
  size_t content_off;
  size_t clen;
  size_t next_off;
} der_tlv_t;

/* Parse one DER TLV at `off`; returns 1 on success, 0 on error. */
static int der_at(const uint8_t* der, size_t len, size_t off, der_tlv_t* out) {
  if (off + 2 > len) return 0;
  out->tag = der[off];
  size_t l = der[off + 1];
  size_t hdr = 2;
  if (l & 0x80) {
    size_t n = l & 0x7f;
    if (n == 0 || n > 4 || off + 2 + n > len) return 0;
    l = 0;
    for (size_t i = 0; i < n; i++) l = (l << 8) | der[off + 2 + i];
    hdr = 2 + n;
  }
  size_t c = off + hdr;
  if (c + l > len) return 0;
  out->hdr_off = off;
  out->content_off = c;
  out->clen = l;
  out->next_off = c + l;
  return 1;
}

static size_t der_hdr_len(size_t clen) {
  if (clen < 0x80) return 2;
  if (clen <= 0xff) return 3;
  if (clen <= 0xffff) return 4;
  return 5;
}

/* Write a DER tag + length header; the caller fills the content afterwards. */
static int der_put_header(uint8_t* out, size_t cap, size_t* w, uint8_t tag,
                          size_t clen) {
  size_t hdr = der_hdr_len(clen);
  if (*w + hdr > cap) return 0;
  out[(*w)++] = tag;
  if (hdr == 2) {
    out[(*w)++] = (uint8_t)clen;
  } else {
    size_t n = hdr - 2;
    out[(*w)++] = (uint8_t)(0x80 | n);
    for (size_t i = n; i > 0; i--)
      out[(*w)++] = (uint8_t)(clen >> (8 * (i - 1)));
  }
  return 1;
}

/* Append raw bytes. */
static int der_put_bytes(uint8_t* out, size_t cap, size_t* w, const void* p,
                         size_t n) {
  if (*w + n > cap) return 0;
  if (n) memcpy(out + *w, p, n);
  *w += n;
  return 1;
}

/* Recompute iqmp = q^-1 mod p. Returns 1 with a malloc'd DER INTEGER content
 * in *out_val / *out_len when the stored iqmp differs from the correct value. */
static int rsa_fix_iqmp(const der_tlv_t* ints, const uint8_t* der,
                        uint8_t** out_val, size_t* out_len) {
  BIGNUM *p = NULL, *q = NULL, *iqmp = NULL, *inv = NULL;
  BN_CTX* ctx = BN_CTX_new();
  int ok = 0;

  if (!ctx) return 0;
  p = BN_bin2bn(der + ints[4].content_off, (int)ints[4].clen, NULL);
  q = BN_bin2bn(der + ints[5].content_off, (int)ints[5].clen, NULL);
  iqmp = BN_bin2bn(der + ints[8].content_off, (int)ints[8].clen, NULL);
  if (!p || !q || !iqmp) goto out;

  inv = BN_mod_inverse(NULL, q, p, ctx);
  if (!inv) goto out;
  if (BN_cmp(inv, iqmp) == 0) goto out; /* iqmp is valid; nothing to repair */

  {
    size_t bytes = (size_t)((BN_num_bits(inv) + 7) / 8);
    uint8_t* val = (uint8_t*)OPENSSL_malloc(bytes + 1);
    if (!val) goto out;
    val[0] = 0;
    size_t len = (size_t)BN_bn2bin(inv, val + 1);
    if (len == 0 || len > bytes) {
      OPENSSL_free(val);
      goto out;
    }
    if (val[1] & 0x80) {
      *out_val = val; /* DER INTEGER content keeps the leading zero byte */
      *out_len = len + 1;
    } else {
      memmove(val, val + 1, len);
      *out_val = val;
      *out_len = len;
    }
    ok = 1;
  }

out:
  BN_free(inv);
  BN_free(iqmp);
  BN_free(q);
  BN_free(p);
  BN_CTX_free(ctx);
  return ok;
}

/* Rebuild the PrivateKeyInfo with optional fixes:
 * - add_null: rewrite the AlgorithmIdentifier with an explicit NULL
 *   parameters field (BoringSSL's rsa_priv_decode() requires it; RFC 8017
 *   A.1 makes it OPTIONAL).
 * - new_iqmp/new_iqmp_len: replace the CRT coefficient (BoringSSL enforces
 *   RSA_check_key() while parsing; Node.js and glibc OpenSSL accept a
 *   malformed iqmp and only lose the CRT fast path).
 * Everything else (version, OID, other CRT fields, optional attributes) is
 * copied verbatim. Returns a malloc'd DER buffer, its size in *out_total,
 * or NULL. */
static uint8_t* rebuild_pkcs8(const uint8_t* in, const der_tlv_t* outer,
                              const der_tlv_t* ver, const der_tlv_t* alg,
                              const der_tlv_t* oid, const der_tlv_t* key,
                              const der_tlv_t* ints, int add_null,
                              const uint8_t* new_iqmp, size_t new_iqmp_len,
                              size_t* out_total) {
  size_t ver_seg_len = ver->next_off - ver->hdr_off;
  size_t oid_seg_len = oid->next_off - oid->hdr_off;
  size_t attrs_len = outer->next_off - key->next_off;

  size_t alg_seg_len = alg->next_off - alg->hdr_off;
  if (add_null)
    alg_seg_len = der_hdr_len(oid_seg_len + 2) + oid_seg_len + 2;

  size_t ints_content_len = 0;
  for (int i = 0; i < (new_iqmp ? 8 : 9); i++)
    ints_content_len += ints[i].next_off - ints[i].hdr_off;
  if (new_iqmp)
    ints_content_len += der_hdr_len(new_iqmp_len) + new_iqmp_len;
  size_t inner_seg_len = der_hdr_len(ints_content_len) + ints_content_len;
  size_t oct_seg_len = der_hdr_len(inner_seg_len) + inner_seg_len;

  size_t seq_content_len = ver_seg_len + alg_seg_len + oct_seg_len + attrs_len;
  size_t total = der_hdr_len(seq_content_len) + seq_content_len;

  uint8_t* fixed = (uint8_t*)OPENSSL_malloc(total);
  if (!fixed) return NULL;
  size_t w = 0;
  int good = der_put_header(fixed, total, &w, 0x30, seq_content_len) &&
             der_put_bytes(fixed, total, &w, in + ver->hdr_off, ver_seg_len);
  if (good && add_null) {
    good = der_put_header(fixed, total, &w, 0x30, oid_seg_len + 2) &&
           der_put_bytes(fixed, total, &w, in + oid->hdr_off, oid_seg_len) &&
           der_put_header(fixed, total, &w, 0x05, 0);
  } else if (good) {
    good = der_put_bytes(fixed, total, &w, in + alg->hdr_off, alg_seg_len);
  }
  good = good && der_put_header(fixed, total, &w, 0x04, inner_seg_len) &&
         der_put_header(fixed, total, &w, 0x30, ints_content_len);
  for (int i = 0; good && i < (new_iqmp ? 8 : 9); i++)
    good = der_put_bytes(fixed, total, &w, in + ints[i].hdr_off,
                         ints[i].next_off - ints[i].hdr_off);
  if (good && new_iqmp)
    good = der_put_header(fixed, total, &w, 0x02, new_iqmp_len) &&
           der_put_bytes(fixed, total, &w, new_iqmp, new_iqmp_len);
  if (good && attrs_len)
    good = der_put_bytes(fixed, total, &w, in + key->next_off, attrs_len);
  if (!good || w != total) {
    OPENSSL_free(fixed);
    return NULL;
  }
  *out_total = total;
  return fixed;
}

/* Re-import a rebuilt PrivateKeyInfo through native BoringSSL, so every
 * other RSA_check_key invariant still holds. Returns an EVP_PKEY or NULL. */
static EVP_PKEY* reimport_fixed(const uint8_t* fixed, size_t total) {
  const uint8_t* fp = fixed;
  PKCS8_PRIV_KEY_INFO* p8_fixed =
      d2i_PKCS8_PRIV_KEY_INFO(NULL, &fp, (long)total);
  if (!p8_fixed) return NULL;
  EVP_PKEY* ret = EVP_PKCS82PKEY(p8_fixed);
  PKCS8_PRIV_KEY_INFO_free(p8_fixed);
  return ret;
}

EVP_PKEY* jsrt_EVP_PKCS82PKEY(const PKCS8_PRIV_KEY_INFO* p8) {
  /* Fast path: standard BoringSSL handling covers every RFC-conforming key. */
  EVP_PKEY* ret = EVP_PKCS82PKEY(p8);
  if (ret) return ret;
  ERR_clear_error();

  uint8_t* der = NULL;
  int der_len = i2d_PKCS8_PRIV_KEY_INFO(p8, &der);
  if (der_len <= 0 || !der) return NULL;

  const uint8_t* in = der;
  size_t len = (size_t)der_len;
  der_tlv_t outer, ver, alg, key, oid, params, inner;
  der_tlv_t ints[9];
  do {
    if (!der_at(in, len, 0, &outer) || outer.tag != 0x30) break;
    if (!der_at(in, len, outer.content_off, &ver) || ver.tag != 0x02) break;
    if (!der_at(in, len, ver.next_off, &alg) || alg.tag != 0x30) break;
    if (!der_at(in, len, alg.next_off, &key) || key.tag != 0x04) break;

    /* AlgorithmIdentifier must be rsaEncryption, either with omitted NULL
     * parameters (SEQ{OID}) or with explicit NULL (SEQ{OID, NULL}). */
    size_t aend = der_at(in, len, alg.content_off, &oid) ? oid.next_off : 0;
    if (!aend || oid.tag != 0x06 || oid.clen != sizeof(kRsaOidContent) ||
        memcmp(in + oid.content_off, kRsaOidContent, oid.clen) != 0) {
      break;
    }
    int add_null = 0;
    if (aend == alg.next_off) {
      add_null = 1;
    } else if (!der_at(in, len, aend, &params) || params.tag != 0x05 ||
               params.clen != 0 || params.next_off != alg.next_off) {
      break;
    }

    /* Inner RSAPrivateKey: SEQ { version, n, e, d, p, q, dmp1, dmq1, iqmp }. */
    if (!der_at(in, len, key.content_off, &inner) || inner.tag != 0x30 ||
        inner.next_off != key.next_off) {
      break;
    }
    size_t pos = inner.content_off;
    int parsed = 1;
    for (int i = 0; i < 9 && parsed; i++) {
      parsed = der_at(in, len, pos, &ints[i]) && ints[i].tag == 0x02;
      pos = parsed ? ints[i].next_off : pos;
    }
    if (!parsed || pos != inner.next_off) break;

    /* Tolerant path 1: restore explicit NULL parameters (RFC 8017 A.1 makes
     * them OPTIONAL; BoringSSL's rsa_priv_decode() requires them, glibc
     * OpenSSL and Node.js accept both forms). */
    if (add_null) {
      size_t total = 0;
      uint8_t* fixed = rebuild_pkcs8(in, &outer, &ver, &alg, &oid, &key, ints,
                                     1, NULL, 0, &total);
      if (fixed) {
        ret = reimport_fixed(fixed, total);
        OPENSSL_free(fixed);
      }
      if (ret) break;
      ERR_clear_error();
    }

    /* Tolerant path 2: BoringSSL's RSA_parse_private_key() enforces
     * RSA_check_key() and rejects keys whose CRT coefficient iqmp is not
     * q^-1 mod p (RSA_R_CRT_VALUES_INCORRECT), while glibc OpenSSL and
     * Node.js accept them and decrypt correctly (only the CRT fast path is
     * affected). Some field keys carry an iqmp corrupted by a few bytes
     * while n, e, d, p, q, dmp1, dmq1 are all valid. Recompute iqmp and let
     * native BoringSSL re-validate the repaired key. When the
     * AlgorithmIdentifier also lacked NULL parameters, both fixes are
     * combined. */
    uint8_t* inv_der = NULL;
    size_t inv_len = 0;
    if (rsa_fix_iqmp(ints, in, &inv_der, &inv_len)) {
      size_t total = 0;
      uint8_t* fixed =
          rebuild_pkcs8(in, &outer, &ver, &alg, &oid, &key, ints, add_null,
                        inv_der, inv_len, &total);
      OPENSSL_free(inv_der);
      if (fixed) {
        ret = reimport_fixed(fixed, total);
        OPENSSL_free(fixed);
      }
    }
  } while (0);
  OPENSSL_free(der);
  return ret;
}

#endif /* OPENSSL_IS_BORINGSSL */
