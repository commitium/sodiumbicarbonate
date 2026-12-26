/* The parts that keep the phone's secrets: hashes and ciphers against published examples, and what is made of them. */
#include <endian.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "aes.h"
#include "sha256.h"
#include "soc/rpmb.h"
#include "soc/titan.h"

static unsigned mistakes;

static void check(const char *what, bool right)
{
    if (!right) {
        printf("wrong: %s\n", what);
        mistakes++;
    }
}

static void check_hex(const char *what, const uint8_t *data, size_t length, const char *expected)
{
    char text[129] = "";

    for (size_t i = 0; i < length; i++)
        snprintf(text + 2 * i, 3, "%02x", data[i]);
    check(what, !strcmp(text, expected));
}

static void ciphers(void)
{
    static const uint8_t message[16] = { 0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96,
                                         0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a };
    static const uint8_t key[16] = { 0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6,
                                     0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c };
    static const char *const expected[] = { "69c4e0d86a7b0430d8cdb78070b4c55a", "dda97ca4864cdfe06eaf70a0ec0d7191",
                                            "8ea2b7ca516745bfeafc49904b496089" };
    uint8_t digest[32], long_key[32], block[16];
    struct sha256 s;
    struct hmac h;
    struct aes a;

    sha256_start(&s);
    sha256_add(&s, "abc", 3);
    sha256_end(&s, digest);
    check_hex("SHA-256", digest, 32, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    sha256_start(&s);
    sha256_add(&s, "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56);
    sha256_end(&s, digest);
    check_hex("SHA-256 of two blocks", digest, 32, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    hmac_start(&h, "Jefe", 4);
    hmac_add(&h, "what do ya want for nothing?", 28);
    hmac_end(&h, digest);
    check_hex("HMAC", digest, 32, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    for (unsigned i = 0; i < 32; i++)
        long_key[i] = (uint8_t)i;
    for (unsigned i = 0; i < 3; i++) {
        for (unsigned j = 0; j < 16; j++)
            block[j] = (uint8_t)(j * 0x11);
        aes_start(&a, long_key, 16 + 8 * i);
        aes_encrypt(&a, block);
        check_hex("AES", block, 16, expected[i]);
        aes_decrypt(&a, block);
        check_hex("AES, back", block, 16, "00112233445566778899aabbccddeeff");
    }
    aes_start(&a, key, 16);
    aes_cmac(&a, message, 0, block);
    check_hex("CMAC of nothing", block, 16, "bb1d6929e95937287fa37d129b756746");
    aes_cmac(&a, message, 16, block);
    check_hex("CMAC", block, 16, "070a16b46b4d4144f79bdd9dd04a287c");
}

static void sign(struct rpmb_frame *f, size_t count, const uint8_t key[32])
{
    struct hmac h;

    hmac_start(&h, key, 32);
    for (size_t i = 0; i < count; i++)
        hmac_add(&h, f[i].data, 284);
    hmac_end(&h, f[count - 1].mac);
}

static unsigned result(struct rpmb *r, unsigned type)
{
    struct rpmb_frame f = { .type = htobe16(5) };

    check("asking for the result", rpmb_send(r, &f, 1) && rpmb_receive(r, &f, 1));
    check("kind of the result", be16toh(f.type) == type << 8);
    return be16toh(f.result);
}

static void protected_memory(const char *file)
{
    static const uint8_t key[32] = "a key of up to 32 bytes";
    struct rpmb r = { 0 };
    struct rpmb_frame f[2] = { 0 }, copy;

    unlink(file);
    check("a new file", rpmb_open(&r, file));
    f[0].type = htobe16(2);
    check("counter without a key", rpmb_send(&r, f, 1) && rpmb_receive(&r, f, 1) && be16toh(f[0].result) == 7);
    memset(f, 0, sizeof(f));
    memcpy(f[0].mac, key, 32);
    f[0].type = htobe16(1);
    check("set the key", rpmb_send(&r, f, 1) && !result(&r, 1));
    check("only once", rpmb_send(&r, f, 1) && result(&r, 1) == 1);
    memset(f, 0, sizeof(f));
    for (unsigned i = 0; i < 2; i++) {
        memset(f[i].data, 0x11 * (i + 1), 256);
        f[i].type = htobe16(3);
        f[i].address = htobe16(7);
        f[i].count = htobe16(2);
    }
    sign(f, 2, key);
    check("write", rpmb_send(&r, f, 2) && !result(&r, 3));
    check("not again with the same counter", rpmb_send(&r, f, 2) && result(&r, 3) == 3);
    f[0].data[0] ^= 1;
    check("not without the key", rpmb_send(&r, f, 2) && result(&r, 3) == 2);
    rpmb_close(&r);
    r = (struct rpmb){ 0 };
    check("the file again", rpmb_open(&r, file));
    memset(f, 0, sizeof(f));
    f[0].type = htobe16(4);
    f[0].address = htobe16(8);
    f[0].nonce[3] = 9;
    check("read", rpmb_send(&r, f, 1) && rpmb_receive(&r, f, 1));
    check("what was written", !f[0].result && f[0].data[0] == 0x22 && f[0].data[255] == 0x22 && f[0].nonce[3] == 9);
    copy = f[0];
    sign(&copy, 1, key);
    check("signature", !memcmp(copy.mac, f[0].mac, 32));
    rpmb_close(&r);
    unlink(file);
}

static uint64_t now;

static uint64_t clock_now(void *unused)
{
    (void)unused;
    return now;
}

static void titan(const char *file)
{
    static struct titan t;
    /* Slot 3, 16 bytes of key and 16 of value. */
    uint8_t message[38] = { 0x08, 3, 0x12, 16, [4] = 'k', [20] = 0x1a, 16, 'v' }, answer[64];
    uint32_t length = sizeof(answer), status;

    unlink(file);
    check("a new chip", titan_init(&t, file));
    t.now = clock_now;
    check("write a secret", !titan_call(&t, 3, 1, message, sizeof(message), answer, &length) && !length);
    titan_free(&t);
    memset(&t, 0, sizeof(t));
    check("the chip again", titan_init(&t, file));
    t.now = clock_now;
    message[4] = 'x';
    for (unsigned i = 0; i < 5; i++) {
        length = sizeof(answer);
        check("the wrong key", !titan_call(&t, 3, 2, message, 20, answer, &length) && answer[1] == 1);
    }
    message[4] = 'k';
    length = sizeof(answer);
    check("too many tries", !titan_call(&t, 3, 2, message, 20, answer, &length) && answer[1] == 2);
    now += 30000;

    /* The right one, through the bus. */
    check("send", titan_transfer(&t, 0x60030000 | 20, message, 20) && titan_transfer(&t, 0x00030002, message, 8));
    check("status", titan_transfer(&t, 0xc0030000, answer, 16));
    memcpy(&status, answer, 4);
    check("done", status == 0x80000000 && answer[4] == 18);
    check("receive", titan_transfer(&t, 0xe0030000, answer, 18) && answer[0] == 0x1a && answer[2] == 'v');
    check("clear", titan_transfer(&t, 0x40030000, answer, 0) && titan_transfer(&t, 0xc0030000, answer, 16));
    check_hex("status when idle", answer, 16, "000000000000100001000000c1540000");
    titan_free(&t);
    unlink(file);
}

int main(int argc, char **argv)
{
    char name[4096];

    if (argc != 2)
        return 2;
    ciphers();
    snprintf(name, sizeof(name), "%s.rpmb", argv[1]);
    protected_memory(name);
    snprintf(name, sizeof(name), "%s.titan", argv[1]);
    titan(name);
    return mistakes != 0;
}
