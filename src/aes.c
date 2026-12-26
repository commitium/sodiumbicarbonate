#include "aes.h"

#include <string.h>

static uint8_t sbox[256], inverse[256];

static uint8_t twice(uint8_t v)
{
    return (uint8_t)(v << 1 ^ (v >> 7) * 0x1b);
}

static uint8_t times(uint8_t a, uint8_t b)
{
    uint8_t r = 0;

    for (; b; b >>= 1, a = twice(a))
        if (b & 1)
            r ^= a;
    return r;
}

__attribute__((constructor)) static void make_tables(void)
{
    uint8_t p = 1, q = 1;                       /* p goes through all numbers but 0, q is 1 / p */

    do {
        uint8_t v;

        p ^= twice(p);                          /* times 3 */
        q ^= (uint8_t)(q << 1);                 /* divided by 3 */
        q ^= (uint8_t)(q << 2);
        q ^= (uint8_t)(q << 4);
        q ^= (q >> 7) * 0x09;
        v = 0x63 ^ q;
        for (unsigned i = 1; i < 5; i++)
            v ^= (uint8_t)(q << i | q >> (8 - i));
        sbox[p] = v;
    } while (p != 1);
    sbox[0] = 0x63;
    for (unsigned i = 0; i < 256; i++)
        inverse[sbox[i]] = (uint8_t)i;
}

void aes_start(struct aes *a, const uint8_t *key, size_t length)
{
    unsigned words = (unsigned)length / 4;
    uint8_t *w = a->round_key[0], constant = 1;

    a->rounds = words + 6;
    memcpy(w, key, length);
    for (unsigned i = words; i < 4 * (a->rounds + 1); i++) {
        uint8_t t[4];

        memcpy(t, w + 4 * (i - 1), 4);
        if (i % words == 0) {
            uint8_t first = t[0];

            t[0] = sbox[t[1]] ^ constant;
            t[1] = sbox[t[2]];
            t[2] = sbox[t[3]];
            t[3] = sbox[first];
            constant = twice(constant);
        } else if (words > 6 && i % words == 4) {
            for (unsigned j = 0; j < 4; j++)
                t[j] = sbox[t[j]];
        }
        for (unsigned j = 0; j < 4; j++)
            w[4 * i + j] = w[4 * (i - words) + j] ^ t[j];
    }
}

static void add(uint8_t b[16], const uint8_t k[16])
{
    for (unsigned i = 0; i < 16; i++)
        b[i] ^= k[i];
}

/* Bytes through the table, and rows moved: row r by r columns. */
static void substitute(uint8_t b[16], const uint8_t table[256], unsigned direction)
{
    uint8_t t[16];

    for (unsigned i = 0; i < 16; i++)
        t[i] = table[b[(i + 4 * (i % 4) * direction) % 16]];
    memcpy(b, t, 16);
}

static void mix(uint8_t b[16], const uint8_t factor[4])
{
    for (uint8_t *c = b; c < b + 16; c += 4) {
        uint8_t t[4] = { 0 };

        for (unsigned i = 0; i < 4; i++)
            for (unsigned j = 0; j < 4; j++)
                t[i] ^= times(c[j], factor[(j + 4 - i) % 4]);
        memcpy(c, t, 4);
    }
}

void aes_encrypt(const struct aes *a, uint8_t block[16])
{
    static const uint8_t factor[4] = { 2, 3, 1, 1 };

    add(block, a->round_key[0]);
    for (unsigned i = 1; i <= a->rounds; i++) {
        substitute(block, sbox, 1);
        if (i < a->rounds)
            mix(block, factor);
        add(block, a->round_key[i]);
    }
}

void aes_decrypt(const struct aes *a, uint8_t block[16])
{
    static const uint8_t factor[4] = { 14, 11, 13, 9 };

    for (unsigned i = a->rounds; i; i--) {
        add(block, a->round_key[i]);
        if (i < a->rounds)
            mix(block, factor);
        substitute(block, inverse, 3);
    }
    add(block, a->round_key[0]);
}

/* A block as a number, times 2. */
static void twice_block(uint8_t b[16])
{
    uint8_t carry = b[0] >> 7;

    for (unsigned i = 0; i < 16; i++)
        b[i] = (uint8_t)(b[i] << 1 | (i < 15 ? b[i + 1] >> 7 : 0));
    b[15] ^= carry * 0x87;
}

void aes_cmac(const struct aes *a, const uint8_t *data, size_t length, uint8_t mac[16])
{
    uint8_t last[16] = { 0 }, extra[16] = { 0 };

    aes_encrypt(a, extra);
    twice_block(extra);
    memset(mac, 0, 16);
    for (; length > 16; data += 16, length -= 16) {
        add(mac, data);
        aes_encrypt(a, mac);
    }
    memcpy(last, data, length);
    if (length < 16) {
        last[length] = 0x80;
        twice_block(extra);
    }
    add(mac, last);
    add(mac, extra);
    aes_encrypt(a, mac);
}
