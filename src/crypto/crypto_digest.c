#include "crypto_digest.h"

// Static OpenSSL mode - use statically linked OpenSSL functions
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <stdlib.h>
#include <string.h>

#include "../util/debug.h"

// Get OpenSSL EVP_MD for algorithm (static linking)
static const EVP_MD* get_openssl_md_static(jsrt_crypto_algorithm_t alg) {
  switch (alg) {
    case JSRT_CRYPTO_ALG_MD5:
      return EVP_md5();
    case JSRT_CRYPTO_ALG_SHA1:
      return EVP_sha1();
    case JSRT_CRYPTO_ALG_SHA224:
      return EVP_sha224();
    case JSRT_CRYPTO_ALG_SHA256:
      return EVP_sha256();
    case JSRT_CRYPTO_ALG_SHA384:
      return EVP_sha384();
    case JSRT_CRYPTO_ALG_SHA512:
      return EVP_sha512();
    default:
      return NULL;
  }
}

// Get digest size for algorithm (static linking)
static size_t get_digest_size_static(jsrt_crypto_algorithm_t alg) {
  const EVP_MD* md = get_openssl_md_static(alg);
  if (!md) {
    // Fallback to known sizes
    switch (alg) {
      case JSRT_CRYPTO_ALG_MD5:
        return 16;
      case JSRT_CRYPTO_ALG_SHA1:
        return 20;
      case JSRT_CRYPTO_ALG_SHA224:
        return 28;
      case JSRT_CRYPTO_ALG_SHA256:
        return 32;
      case JSRT_CRYPTO_ALG_SHA384:
        return 48;
      case JSRT_CRYPTO_ALG_SHA512:
        return 64;
      case JSRT_CRYPTO_ALG_SM3:
        return 32;
      default:
        return 0;
    }
  }

  return EVP_MD_size(md);
}


// ============================================================================
// SM3 (GB/T 32905-2016) — BoringSSL/OpenSSL builds here do not expose
// EVP_sm3(), so the digest is implemented locally. Used by createHash("sm3").
// ============================================================================
typedef struct {
  uint32_t v[8];
  uint8_t buf[64];
  size_t buf_len;
  uint64_t total_len;
} jsrt_sm3_ctx_t;

static uint32_t sm3_rotl(uint32_t x, int n) {
  n &= 31;
  if (n == 0) return x;
  return (x << n) | (x >> (32 - n));
}

static uint32_t sm3_p0(uint32_t x) { return x ^ sm3_rotl(x, 9) ^ sm3_rotl(x, 17); }

static uint32_t sm3_p1(uint32_t x) { return x ^ sm3_rotl(x, 15) ^ sm3_rotl(x, 23); }

static uint32_t sm3_ff(uint32_t x, uint32_t y, uint32_t z, int j) {
  if (j < 16) return x ^ y ^ z;
  return (x & y) | (x & z) | (y & z);
}

static uint32_t sm3_gg(uint32_t x, uint32_t y, uint32_t z, int j) {
  if (j < 16) return x ^ y ^ z;
  return (x & y) | ((~x) & z);
}

static void sm3_compress(jsrt_sm3_ctx_t* c, const uint8_t block[64]) {
  uint32_t w[68], w1[64];
  for (int i = 0; i < 16; i++) {
    w[i] = ((uint32_t)block[i * 4] << 24) | ((uint32_t)block[i * 4 + 1] << 16) |
           ((uint32_t)block[i * 4 + 2] << 8) | (uint32_t)block[i * 4 + 3];
  }
  for (int j = 16; j < 68; j++) {
    w[j] = sm3_p1(w[j - 16] ^ w[j - 9] ^ sm3_rotl(w[j - 3], 15)) ^ sm3_rotl(w[j - 13], 7) ^ w[j - 6];
  }
  for (int j = 0; j < 64; j++) w1[j] = w[j] ^ w[j + 4];

  uint32_t a = c->v[0], b = c->v[1], cc = c->v[2], d = c->v[3];
  uint32_t e = c->v[4], f = c->v[5], g = c->v[6], h = c->v[7];

  for (int j = 0; j < 64; j++) {
    uint32_t tj = (j < 16) ? 0x79CC4519u : 0x7A879D8Au;
    uint32_t ss1 = sm3_rotl(sm3_rotl(a, 12) + e + sm3_rotl(tj, j), 7);
    uint32_t ss2 = ss1 ^ sm3_rotl(a, 12);
    uint32_t tt1 = sm3_ff(a, b, cc, j) + d + ss2 + w1[j];
    uint32_t tt2 = sm3_gg(e, f, g, j) + h + ss1 + w[j];
    d = cc;
    cc = sm3_rotl(b, 9);
    b = a;
    a = tt1;
    h = g;
    g = sm3_rotl(f, 19);
    f = e;
    e = sm3_p0(tt2);
  }

  c->v[0] ^= a; c->v[1] ^= b; c->v[2] ^= cc; c->v[3] ^= d;
  c->v[4] ^= e; c->v[5] ^= f; c->v[6] ^= g; c->v[7] ^= h;
}

static void sm3_init(jsrt_sm3_ctx_t* c) {
  c->v[0] = 0x7380166Fu; c->v[1] = 0x4914B2B9u; c->v[2] = 0x172442D7u; c->v[3] = 0xDA8A0600u;
  c->v[4] = 0xA96F30BCu; c->v[5] = 0x163138AAu; c->v[6] = 0xE38DEE4Du; c->v[7] = 0xB0FB0E4Eu;
  c->buf_len = 0;
  c->total_len = 0;
}

static void sm3_update(jsrt_sm3_ctx_t* c, const uint8_t* data, size_t len) {
  c->total_len += (uint64_t)len * 8u;
  if (c->buf_len) {
    size_t need = 64 - c->buf_len;
    if (len < need) {
      memcpy(c->buf + c->buf_len, data, len);
      c->buf_len += len;
      return;
    }
    memcpy(c->buf + c->buf_len, data, need);
    sm3_compress(c, c->buf);
    data += need;
    len -= need;
    c->buf_len = 0;
  }
  while (len >= 64) {
    sm3_compress(c, data);
    data += 64;
    len -= 64;
  }
  if (len) {
    memcpy(c->buf, data, len);
    c->buf_len = len;
  }
}

static void sm3_final(jsrt_sm3_ctx_t* c, uint8_t out[32]) {
  uint64_t bits = c->total_len;
  c->buf[c->buf_len++] = 0x80;
  if (c->buf_len > 56) {
    memset(c->buf + c->buf_len, 0, 64 - c->buf_len);
    sm3_compress(c, c->buf);
    c->buf_len = 0;
  }
  memset(c->buf + c->buf_len, 0, 56 - c->buf_len);
  for (int i = 0; i < 8; i++) {
    c->buf[56 + i] = (uint8_t)(bits >> (56 - 8 * i));
  }
  sm3_compress(c, c->buf);
  for (int i = 0; i < 8; i++) {
    out[i * 4] = (uint8_t)(c->v[i] >> 24);
    out[i * 4 + 1] = (uint8_t)(c->v[i] >> 16);
    out[i * 4 + 2] = (uint8_t)(c->v[i] >> 8);
    out[i * 4 + 3] = (uint8_t)(c->v[i]);
  }
}

static int sm3_digest_data(const uint8_t* input, size_t input_len, uint8_t** output, size_t* output_len) {
  jsrt_sm3_ctx_t c;
  sm3_init(&c);
  if (input && input_len) sm3_update(&c, input, input_len);
  *output = malloc(32);
  if (!*output) return -1;
  sm3_final(&c, *output);
  *output_len = 32;
  return 0;
}

// Perform digest operation (blocking, for worker thread) - static linking
int jsrt_crypto_digest_data(jsrt_crypto_algorithm_t alg, const uint8_t* input, size_t input_len, uint8_t** output,
                            size_t* output_len) {
  if (alg == JSRT_CRYPTO_ALG_SM3) {
    return sm3_digest_data(input, input_len, output, output_len);
  }
  const EVP_MD* md = get_openssl_md_static(alg);
  if (!md) {
    JSRT_Debug("JSRT_Crypto_Digest: Unsupported algorithm");
    return -1;
  }

  // Create digest context
  EVP_MD_CTX* ctx = EVP_MD_CTX_new();
  if (!ctx) {
    JSRT_Debug("JSRT_Crypto_Digest: Failed to create digest context");
    return -1;
  }

  // Initialize digest
  if (EVP_DigestInit_ex(ctx, md, NULL) != 1) {
    EVP_MD_CTX_free(ctx);
    JSRT_Debug("JSRT_Crypto_Digest: Failed to initialize digest");
    return -1;
  }

  // Update with input data
  if (EVP_DigestUpdate(ctx, input, input_len) != 1) {
    EVP_MD_CTX_free(ctx);
    JSRT_Debug("JSRT_Crypto_Digest: Failed to update digest");
    return -1;
  }

  // Get digest size and allocate output buffer
  size_t digest_size = get_digest_size_static(alg);
  if (digest_size == 0) {
    EVP_MD_CTX_free(ctx);
    JSRT_Debug("JSRT_Crypto_Digest: Invalid digest size");
    return -1;
  }

  *output = malloc(digest_size);
  if (!*output) {
    EVP_MD_CTX_free(ctx);
    JSRT_Debug("JSRT_Crypto_Digest: Failed to allocate output buffer");
    return -1;
  }

  // Finalize digest
  unsigned int final_size;
  if (EVP_DigestFinal_ex(ctx, *output, &final_size) != 1) {
    free(*output);
    *output = NULL;
    EVP_MD_CTX_free(ctx);
    JSRT_Debug("JSRT_Crypto_Digest: Failed to finalize digest");
    return -1;
  }

  *output_len = final_size;

  // Clean up context
  EVP_MD_CTX_free(ctx);

  JSRT_Debug("JSRT_Crypto_Digest: Successfully computed %s digest (%zu bytes)", jsrt_crypto_algorithm_to_string(alg),
             *output_len);
  return 0;
}
