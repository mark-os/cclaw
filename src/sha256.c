#include "sha256.h"
#include "monocypher.h"
#include <string.h>

static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define ROTR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static uint32_t load_be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void store_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static void compress(uint32_t h[8], const uint8_t *blk) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) w[i] = load_be32(blk + 4 * i);
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROTR(w[i - 15], 7) ^ ROTR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROTR(w[i - 2], 17) ^ ROTR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], k = h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = k + (ROTR(e, 6) ^ ROTR(e, 11) ^ ROTR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        uint32_t t2 = (ROTR(a, 2) ^ ROTR(a, 13) ^ ROTR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        k = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += k;
    crypto_wipe(w, sizeof(w));
}

void sha256_init(Sha256 *s) {
    static const uint32_t iv[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                    0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    memcpy(s->h, iv, sizeof(iv));
    s->bytes = 0;
    s->n = 0;
}

void sha256_update(Sha256 *s, const void *data, size_t n) {
    const uint8_t *p = data;
    if (!n) return;
    s->bytes += n;
    if (s->n) {
        size_t take = SHA256_BLOCK - s->n < n ? SHA256_BLOCK - s->n : n;
        memcpy(s->buf + s->n, p, take);
        s->n += take; p += take; n -= take;
        if (s->n < SHA256_BLOCK) return;
        compress(s->h, s->buf);
        s->n = 0;
    }
    for (; n >= SHA256_BLOCK; p += SHA256_BLOCK, n -= SHA256_BLOCK) compress(s->h, p);
    if (n) memcpy(s->buf, p, n);
    s->n = n;
}

void sha256_final(Sha256 *s, uint8_t out[SHA256_LEN]) {
    uint64_t bits = s->bytes * 8;
    s->buf[s->n++] = 0x80;
    if (s->n > SHA256_BLOCK - 8) {
        memset(s->buf + s->n, 0, SHA256_BLOCK - s->n);
        compress(s->h, s->buf);
        s->n = 0;
    }
    memset(s->buf + s->n, 0, SHA256_BLOCK - 8 - s->n);
    for (int i = 0; i < 8; i++) s->buf[SHA256_BLOCK - 1 - i] = (uint8_t)(bits >> (8 * i));
    compress(s->h, s->buf);
    for (int i = 0; i < 8; i++) store_be32(out + 4 * i, s->h[i]);
    crypto_wipe(s, sizeof(*s));
}

void sha256(const void *data, size_t n, uint8_t out[SHA256_LEN]) {
    Sha256 s;
    sha256_init(&s);
    sha256_update(&s, data, n);
    sha256_final(&s, out);
}

void hmac_sha256_init(HmacSha256 *h, const void *key, size_t klen) {
    uint8_t k[SHA256_BLOCK] = {0}, pad[SHA256_BLOCK];
    if (klen > SHA256_BLOCK) sha256(key, klen, k);
    else if (klen) memcpy(k, key, klen);
    for (int i = 0; i < SHA256_BLOCK; i++) pad[i] = k[i] ^ 0x36;
    sha256_init(&h->inner);
    sha256_update(&h->inner, pad, sizeof(pad));
    for (int i = 0; i < SHA256_BLOCK; i++) pad[i] = k[i] ^ 0x5c;
    sha256_init(&h->outer);
    sha256_update(&h->outer, pad, sizeof(pad));
    crypto_wipe(k, sizeof(k));
    crypto_wipe(pad, sizeof(pad));
}

void hmac_sha256_update(HmacSha256 *h, const void *data, size_t n) {
    sha256_update(&h->inner, data, n);
}

void hmac_sha256_final(HmacSha256 *h, uint8_t out[SHA256_LEN]) {
    uint8_t in[SHA256_LEN];
    sha256_final(&h->inner, in);
    sha256_update(&h->outer, in, sizeof(in));
    sha256_final(&h->outer, out);
    crypto_wipe(in, sizeof(in));
    crypto_wipe(h, sizeof(*h));
}

void hmac_sha256(const void *key, size_t klen, const void *data, size_t n,
                 uint8_t out[SHA256_LEN]) {
    HmacSha256 h;
    hmac_sha256_init(&h, key, klen);
    hmac_sha256_update(&h, data, n);
    hmac_sha256_final(&h, out);
}
