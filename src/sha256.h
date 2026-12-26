/* SHA-256 (FIPS 180-4) and HMAC with it (RFC 2104). */
#ifndef G6_SHA256_H
#define G6_SHA256_H

#include <stddef.h>
#include <stdint.h>

enum { SHA256_SIZE = 32 };

struct sha256 {
    uint32_t state[8];
    uint8_t block[64];
    uint64_t length;                    /* so far, in bytes */
};

void sha256_start(struct sha256 *s);
void sha256_add(struct sha256 *s, const void *data, size_t length);
void sha256_end(struct sha256 *s, uint8_t digest[SHA256_SIZE]);

/* The key has at most 64 bytes. */
struct hmac {
    struct sha256 inner, outer;
};

void hmac_start(struct hmac *h, const void *key, size_t length);
void hmac_add(struct hmac *h, const void *data, size_t length);
void hmac_end(struct hmac *h, uint8_t tag[SHA256_SIZE]);

#endif
