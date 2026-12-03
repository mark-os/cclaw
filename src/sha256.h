#ifndef CCLAW_SHA256_H
#define CCLAW_SHA256_H

/* SHA-256 (FIPS 180-4) and HMAC-SHA256 (RFC 2104), plain C11: what a
 * js_eval script needs to sign an API request (AWS SigV4, webhook HMAC,
 * JWT HS256). Monocypher, vendored for the rest, has no SHA-256. */

#include <stddef.h>
#include <stdint.h>

#define SHA256_LEN   32
#define SHA256_BLOCK 64

typedef struct {
    uint32_t h[8];
    uint64_t bytes;          /* hashed so far */
    uint8_t buf[SHA256_BLOCK];
    size_t n;                /* bytes waiting in buf */
} Sha256;

void sha256_init(Sha256 *s);
void sha256_update(Sha256 *s, const void *data, size_t n);
void sha256_final(Sha256 *s, uint8_t out[SHA256_LEN]);   /* wipes s */
void sha256(const void *data, size_t n, uint8_t out[SHA256_LEN]);

typedef struct {
    Sha256 inner, outer;
} HmacSha256;

/* A key longer than a block is hashed first, as RFC 2104 says. */
void hmac_sha256_init(HmacSha256 *h, const void *key, size_t klen);
void hmac_sha256_update(HmacSha256 *h, const void *data, size_t n);
void hmac_sha256_final(HmacSha256 *h, uint8_t out[SHA256_LEN]);   /* wipes h */
void hmac_sha256(const void *key, size_t klen, const void *data, size_t n,
                 uint8_t out[SHA256_LEN]);

#endif
