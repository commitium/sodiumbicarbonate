/* AES (FIPS 197), and CMAC with it (SP 800-38B). */
#ifndef G6_AES_H
#define G6_AES_H

#include <stddef.h>
#include <stdint.h>

struct aes {
    uint8_t round_key[15][16];
    unsigned rounds;
};

/* The key has 16, 24 or 32 bytes. */
void aes_start(struct aes *a, const uint8_t *key, size_t length);
void aes_encrypt(const struct aes *a, uint8_t block[16]);
void aes_decrypt(const struct aes *a, uint8_t block[16]);
void aes_cmac(const struct aes *a, const uint8_t *data, size_t length, uint8_t mac[16]);

#endif
