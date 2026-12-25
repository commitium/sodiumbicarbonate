#include <string.h>

#include "cpu/cpu.h"

#define ROW(mask, value, ones, name, features, ...) \
    { mask, value, name, features, { __VA_ARGS__ } },
const struct a64_encoding a64_encodings[] = {
#include "cpu/a64_table.inc"
};
#undef ROW
const unsigned a64_nencodings = sizeof(a64_encodings) / sizeof(a64_encodings[0]);

/* Features this emulator implements. Keep in step with the ID registers. */
static const char *const features[] = {
    "FEAT_FP", "FEAT_AdvSIMD", "FEAT_FP16", "FEAT_CRC32", "FEAT_LSE", "FEAT_LOR", "FEAT_RDM",
    "FEAT_AES", "FEAT_SHA1", "FEAT_SHA256", "FEAT_SHA512", "FEAT_SHA3", "FEAT_SM3", "FEAT_SM4", "FEAT_SVE_SM4", "FEAT_DotProd",
    "FEAT_FHM", "FEAT_FCMA", "FEAT_JSCVT", "FEAT_LRCPC", "FEAT_LRCPC2", "FEAT_FlagM",
    "FEAT_FlagM2", "FEAT_FRINTTS", "FEAT_SB", "FEAT_BF16", "FEAT_I8MM", "FEAT_DGH",
    "FEAT_XS", "FEAT_WFxT", "FEAT_HBC", "FEAT_MOPS", "FEAT_RAS", "FEAT_RPRFM",
    "FEAT_PAuth", "FEAT_BTI", "FEAT_MTE", "FEAT_MTE2",
    "FEAT_SVE", "FEAT_SVE2", "FEAT_SVE_AES", "FEAT_SVE_PMULL128", "FEAT_SVE_BitPerm",
    "FEAT_SVE_SHA3", "FEAT_SME", "FEAT_SME2", "FEAT_SME_I16I64", "FEAT_SME_F64F64",
};

static bool have(const char *name, size_t len)
{
    for (unsigned i = 0; i < sizeof(features) / sizeof(features[0]); i++)
        if (strlen(features[i]) == len && !memcmp(features[i], name, len))
            return true;
    return false;
}

/* The string is "TERM TERM ...", all required; a term is "A&B|C". */
bool a64_supported(const struct a64_encoding *e)
{
    const char *p = e->features;

    while (*p) {
        bool term = false;

        for (;;) {
            bool all = true;

            for (;;) {
                size_t len = strcspn(p, "&| ");

                all &= have(p, len);
                p += len;
                if (*p != '&')
                    break;
                p++;
            }
            term |= all;
            if (*p != '|')
                break;
            p++;
        }
        if (!term)
            return false;
        if (*p == ' ')
            p++;
    }
    return true;
}

const struct a64_encoding *a64_lookup(uint32_t insn)
{
    for (unsigned i = 0; i < a64_nencodings; i++) {
        const struct a64_encoding *e = &a64_encodings[i];
        bool excluded = false;

        if ((insn & e->mask) != e->value)
            continue;
        for (int k = 0; k < 3; k++)
            if (e->exclude[k][0] && (insn & e->exclude[k][0]) == e->exclude[k][1])
                excluded = true;
        if (!excluded)
            return e;
    }
    return NULL;
}
