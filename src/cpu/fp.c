#include "cpu/fp.h"

typedef unsigned __int128 u128;

static const struct { int ebits, fbits, bias; } fmts[] = {
    [FP_HALF] = { 5, 10, 15 },
    [FP_SINGLE] = { 8, 23, 127 },
    [FP_DOUBLE] = { 11, 52, 1023 },
    [FP_BFLOAT] = { 8, 7, 127 },
};

enum cls { ZERO, NUM, INF, QNAN, SNAN };

/* A finite non-zero value is sig / 2^63 * 2^exp, with bit 63 of sig set. */
struct num {
    enum cls cls;
    bool sign;
    int exp;
    uint64_t sig;
};

static uint64_t sign_bit(enum fp_format f)
{
    return 1ull << (fp_width(f) - 1);
}

static uint64_t inf(enum fp_format f, bool sign)
{
    return (sign ? sign_bit(f) : 0) |
           ((1ull << fmts[f].ebits) - 1) << fmts[f].fbits;
}

static uint64_t zero(enum fp_format f, bool sign)
{
    return sign ? sign_bit(f) : 0;
}

static uint64_t max_normal(enum fp_format f, bool sign)
{
    return inf(f, sign) - 1;
}

static uint64_t default_nan(enum fp_format f)
{
    return inf(f, false) | 1ull << (fmts[f].fbits - 1);
}

static uint64_t invalid(enum fp_format f, struct fp_state *st)
{
    st->flags |= FPSR_IOC;
    return default_nan(f);
}

static bool flushes(enum fp_format f, const struct fp_state *st)
{
    return f == FP_HALF ? st->fz16 : st->fz;
}

/* cv: format conversion, where FZ16 is ignored and AHP applies. */
static struct num unpack_ex(enum fp_format f, uint64_t v, struct fp_state *st, bool cv)
{
    int fbits = fmts[f].fbits, emax = (1 << fmts[f].ebits) - 1;
    uint64_t frac = v & ((1ull << fbits) - 1);
    int e = (int)(v >> fbits) & emax;
    struct num n = { .sign = (v & sign_bit(f)) != 0 };

    if (e == 0) {
        if (frac && (f == FP_HALF ? st->fz16 && !cv : st->fz)) {
            if (f != FP_HALF)
                st->flags |= FPSR_IDC;
            frac = 0;
        }
        if (!frac) {
            n.cls = ZERO;
        } else {
            int shift = __builtin_clzll(frac);

            n.cls = NUM;
            n.sig = frac << shift;
            n.exp = 1 - fmts[f].bias - fbits + 63 - shift;
        }
    } else if (e == emax && !(f == FP_HALF && cv && st->ahp)) {
        n.cls = !frac ? INF : frac >> (fbits - 1) ? QNAN : SNAN;
    } else {
        n.cls = NUM;
        n.sig = 1ull << 63 | frac << (63 - fbits);
        n.exp = e - fmts[f].bias;
    }
    return n;
}

static struct num unpack(enum fp_format f, uint64_t v, struct fp_state *st)
{
    return unpack_ex(f, v, st, false);
}

static bool is_nan(struct num n)
{
    return n.cls >= QNAN;
}

/* Decide whether to increment, given the discarded bits as a 0.64 fraction. */
static bool round_up(enum fp_round rm, bool sign, bool odd, uint64_t rem)
{
    switch (rm) {
    case RM_NEAREST: return rem > 1ull << 63 || (rem == 1ull << 63 && odd);
    case RM_AWAY: return rem >= 1ull << 63;
    case RM_PLUS: return rem && !sign;
    case RM_MINUS: return rem && sign;
    case RM_ODD: case RM_ODD_INF: return rem && !odd;
    default: return false;
    }
}

static uint64_t round_ex(enum fp_format f, bool sign, int exp, uint64_t sig, bool sticky,
                         enum fp_round rm, struct fp_state *st, bool cv)
{
    int fbits = fmts[f].fbits, bias = fmts[f].bias, emax = (1 << fmts[f].ebits) - 1;
    int biased = exp + bias;
    bool tiny = biased < 1;
    bool ahp = f == FP_HALF && cv && st->ahp;
    uint64_t keep, rem, v;

    if (tiny && (f == FP_HALF ? st->fz16 && !cv : st->fz)) {
        st->flags |= FPSR_UFC;
        return zero(f, sign);
    }
    if (tiny) {
        int shift = 1 - biased;

        if (shift > 63) {
            sticky |= sig != 0;
            sig = 0;
        } else {
            sticky |= (sig & ((1ull << shift) - 1)) != 0;
            sig >>= shift;
        }
        biased = 1;
    } else if (biased > emax + 1) {     /* too large in any case; keep the shift below in range */
        biased = emax + 1;
    }
    keep = sig >> (63 - fbits);
    rem = sig << (fbits + 1) | sticky;
    if (round_up(rm, sign, keep & 1, rem))
        keep++;
    /* The implicit bit adds one to the exponent field, as does a carry. */
    v = ((uint64_t)(biased - 1) << fbits) + keep;

    if (ahp ? v >> (fbits + fmts[f].ebits) != 0 : v >> fbits >= (uint64_t)emax) {
        if (ahp) {      /* no infinity: saturate and signal invalid */
            st->flags |= FPSR_IOC;
            return (sign ? sign_bit(f) : 0) | (sign_bit(f) - 1);
        }
        st->flags |= FPSR_OFC | FPSR_IXC;
        if (rm == RM_NEAREST || rm == RM_AWAY || rm == RM_ODD_INF ||
            (rm == RM_PLUS && !sign) || (rm == RM_MINUS && sign))
            return inf(f, sign);
        return max_normal(f, sign);
    }
    if (rem)
        st->flags |= tiny ? FPSR_IXC | FPSR_UFC : FPSR_IXC;
    return zero(f, sign) | v;
}

static uint64_t round_pack(enum fp_format f, bool sign, int exp, uint64_t sig, bool sticky,
                           struct fp_state *st)
{
    return round_ex(f, sign, exp, sig, sticky, st->rm, st, false);
}

/* Round a 128-bit significand worth sig / 2^127 * 2^exp. */
static uint64_t round_pack128(enum fp_format f, bool sign, int exp, u128 sig, struct fp_state *st)
{
    uint64_t hi = sig >> 64;
    int shift = hi ? __builtin_clzll(hi) : 64 + __builtin_clzll((uint64_t)sig);

    sig <<= shift;
    return round_pack(f, sign, exp - shift, sig >> 64, (uint64_t)sig != 0, st);
}

static uint64_t process_nan(enum fp_format f, uint64_t v, enum cls cls, struct fp_state *st)
{
    if (cls == SNAN) {
        st->flags |= FPSR_IOC;
        v |= 1ull << (fmts[f].fbits - 1);
    }
    return st->dn ? default_nan(f) : v;
}

/* Signalling NaNs win over quiet ones, then the first operand wins. */
static bool nans2(enum fp_format f, uint64_t a, struct num na, uint64_t b, struct num nb,
                  struct fp_state *st, uint64_t *out)
{
    if (na.cls == SNAN)
        *out = process_nan(f, a, SNAN, st);
    else if (nb.cls == SNAN)
        *out = process_nan(f, b, SNAN, st);
    else if (na.cls == QNAN)
        *out = process_nan(f, a, QNAN, st);
    else if (nb.cls == QNAN)
        *out = process_nan(f, b, QNAN, st);
    else
        return false;
    return true;
}

static u128 shift_right_jam(u128 v, int n)
{
    if (n <= 0)
        return v;
    if (n > 127)
        return v != 0;
    return v >> n | ((v & (((u128)1 << n) - 1)) != 0);
}

/*
 * Exact sum of two finite non-zero values given as sig / 2^126 * 2^exp, then
 * rounded. Bit 127 is left free for the carry.
 */
static uint64_t add_round(enum fp_format f, bool sa, int ea, u128 a, bool sb, int eb, u128 b,
                          struct fp_state *st)
{
    int exp = ea > eb ? ea : eb;
    bool sign;
    u128 sum;

    a = shift_right_jam(a, exp - ea);
    b = shift_right_jam(b, exp - eb);
    if (sa == sb) {
        sum = a + b;
        sign = sa;
    } else if (a >= b) {
        sum = a - b;
        sign = sa;
    } else {
        sum = b - a;
        sign = sb;
    }
    if (!sum)
        return zero(f, st->rm == RM_MINUS);
    return round_pack128(f, sign, exp + 1, sum, st);
}

static uint64_t addsub(enum fp_format f, uint64_t a, uint64_t b, bool negate, struct fp_state *st)
{
    struct num na = unpack(f, a, st), nb = unpack(f, b, st);
    uint64_t r;

    if (nans2(f, a, na, b, nb, st, &r))
        return r;
    nb.sign ^= negate;
    if (na.cls == INF && nb.cls == INF && na.sign != nb.sign)
        return invalid(f, st);
    if (na.cls == INF)
        return inf(f, na.sign);
    if (nb.cls == INF)
        return inf(f, nb.sign);
    if (na.cls == ZERO && nb.cls == ZERO)
        return zero(f, na.sign == nb.sign ? na.sign : st->rm == RM_MINUS);
    if (na.cls == ZERO)
        return round_pack(f, nb.sign, nb.exp, nb.sig, false, st);
    if (nb.cls == ZERO)
        return round_pack(f, na.sign, na.exp, na.sig, false, st);
    return add_round(f, na.sign, na.exp, (u128)na.sig << 63,
                     nb.sign, nb.exp, (u128)nb.sig << 63, st);
}

uint64_t fp_add(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st)
{
    return addsub(f, a, b, false, st);
}

uint64_t fp_sub(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st)
{
    return addsub(f, a, b, true, st);
}

static uint64_t mul(enum fp_format f, uint64_t a, uint64_t b, bool extended, struct fp_state *st)
{
    struct num na = unpack(f, a, st), nb = unpack(f, b, st);
    bool sign = na.sign != nb.sign;
    uint64_t r;

    if (nans2(f, a, na, b, nb, st, &r))
        return r;
    if ((na.cls == INF && nb.cls == ZERO) || (na.cls == ZERO && nb.cls == INF)) {
        if (extended)   /* FMULX: 0 * inf = 2 */
            return zero(f, sign) | (uint64_t)(fmts[f].bias + 1) << fmts[f].fbits;
        return invalid(f, st);
    }
    if (na.cls == INF || nb.cls == INF)
        return inf(f, sign);
    if (na.cls == ZERO || nb.cls == ZERO)
        return zero(f, sign);
    return round_pack128(f, sign, na.exp + nb.exp + 1, (u128)na.sig * nb.sig, st);
}

uint64_t fp_mul(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st)
{
    return mul(f, a, b, false, st);
}

uint64_t fp_mulx(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st)
{
    return mul(f, a, b, true, st);
}

uint64_t fp_div(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st)
{
    struct num na = unpack(f, a, st), nb = unpack(f, b, st);
    bool sign = na.sign != nb.sign;
    uint64_t r;
    u128 q;

    if (nans2(f, a, na, b, nb, st, &r))
        return r;
    if (na.cls == nb.cls && (na.cls == INF || na.cls == ZERO))
        return invalid(f, st);
    if (na.cls == INF || nb.cls == ZERO) {
        if (na.cls != INF)
            st->flags |= FPSR_DZC;
        return inf(f, sign);
    }
    if (na.cls == ZERO || nb.cls == INF)
        return zero(f, sign);
    /* q lies in (2^62, 2^64); keep a sticky bit below it. */
    q = ((u128)na.sig << 63) / nb.sig;
    q = q << 1 | (((u128)na.sig << 63) % nb.sig != 0);
    return round_pack128(f, sign, na.exp - nb.exp + 63, q, st);
}

uint64_t fp_sqrt(enum fp_format f, uint64_t a, struct fp_state *st)
{
    struct num n = unpack(f, a, st);
    u128 v, root = 0, bit = (u128)1 << 126;

    if (is_nan(n))
        return process_nan(f, a, n.cls, st);
    if (n.cls == ZERO)
        return zero(f, n.sign);
    if (n.sign)
        return invalid(f, st);
    if (n.cls == INF)
        return inf(f, false);
    /* v / 2^126 is in [1, 4) with an even exponent left over. */
    v = (u128)n.sig << 63;
    if (n.exp & 1) {
        v <<= 1;
        n.exp--;
    }
    for (; bit; bit >>= 2) {
        if (v >= root + bit) {
            v -= root + bit;
            root = (root >> 1) + bit;
        } else {
            root >>= 1;
        }
    }
    return round_pack(f, false, n.exp / 2, (uint64_t)root, v != 0, st);
}

/* halve: divide the exact result by two before rounding (FRSQRTS). */
static uint64_t muladd(enum fp_format f, struct num nc,
                       struct num na, struct num nb, bool halve, struct fp_state *st)
{
    bool sp = na.sign != nb.sign;
    bool bad = (na.cls == INF && nb.cls == ZERO) || (na.cls == ZERO && nb.cls == INF);

    if (bad || ((na.cls == INF || nb.cls == INF) && nc.cls == INF && nc.sign != sp))
        return invalid(f, st);
    if (nc.cls == INF)
        return inf(f, nc.sign);
    if (na.cls == INF || nb.cls == INF)
        return inf(f, sp);
    if (na.cls == ZERO || nb.cls == ZERO) {
        if (nc.cls == ZERO)
            return zero(f, nc.sign == sp ? sp : st->rm == RM_MINUS);
        return round_pack(f, nc.sign, nc.exp - halve, nc.sig, false, st);
    }
    if (nc.cls == ZERO)
        return round_pack128(f, sp, na.exp + nb.exp + 1 - halve, (u128)na.sig * nb.sig, st);
    /* The product has at most 106 significant bits, so >> 1 loses nothing. */
    return add_round(f, nc.sign, nc.exp - halve, (u128)nc.sig << 63,
                     sp, na.exp + nb.exp + 1 - halve, ((u128)na.sig * nb.sig) >> 1, st);
}

static uint64_t muladd_nan(enum fp_format f, uint64_t acc, uint64_t a, uint64_t b,
                           enum fp_format fm, struct fp_state *st)
{
    struct num nc = unpack(f, acc, st), na = unpack(fm, a, st), nb = unpack(fm, b, st);
    bool bad = (na.cls == INF && nb.cls == ZERO) || (na.cls == ZERO && nb.cls == INF);
    const struct { uint64_t v; struct num n; enum fp_format f; } ops[] = {
        { acc, nc, f }, { a, na, fm }, { b, nb, fm }
    };

    if (nc.cls == QNAN && bad)
        return invalid(f, st);
    for (enum cls want = SNAN; want >= QNAN; want--) {
        for (int i = 0; i < 3; i++) {
            uint64_t v = ops[i].v;

            if (ops[i].n.cls != want)
                continue;
            if (ops[i].f != f) {        /* FMLAL: widen the half-precision NaN */
                v = (v & 0x8000) << 16 | 0x7f800000 | (v & 0x3ff) << 13;
            }
            return process_nan(f, v, want, st);
        }
    }
    return muladd(f, nc, na, nb, false, st);
}

uint64_t fp_muladd(enum fp_format f, uint64_t acc, uint64_t a, uint64_t b, struct fp_state *st)
{
    return muladd_nan(f, acc, a, b, f, st);
}

uint64_t fp_muladd_h(uint64_t acc, uint64_t a, uint64_t b, struct fp_state *st)
{
    return muladd_nan(FP_SINGLE, acc, a, b, FP_HALF, st);
}

static uint64_t step(enum fp_format f, uint64_t a, uint64_t b, bool sqrt, struct fp_state *st)
{
    struct num na, nb, nc = { .cls = NUM, .exp = 1, .sig = 1ull << 63 };
    uint64_t r;

    a ^= sign_bit(f);
    na = unpack(f, a, st);
    nb = unpack(f, b, st);
    if (nans2(f, a, na, b, nb, st, &r))
        return r;
    if (sqrt)
        nc.sig |= 1ull << 62;       /* 3.0 instead of 2.0 */
    if ((na.cls == INF && nb.cls == ZERO) || (na.cls == ZERO && nb.cls == INF))
        na.cls = nb.cls = ZERO;     /* 0 * inf counts as zero */
    return muladd(f, nc, na, nb, sqrt, st);
}

uint64_t fp_dot_h(uint64_t acc, uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1,
                  struct fp_state *st)
{
    uint64_t v[4] = { a0, a1, b0, b1 }, d[4], p, sum;
    enum fp_round rm = st->rm;
    bool ahp = st->ahp, zeros;

    st->ahp = false;
    for (unsigned quiet = 0; quiet < 2; quiet++)        /* signalling NaNs come first */
        for (unsigned i = 0; i < 4; i++)
            if ((v[i] & 0x7fff) > 0x7c00 && (v[i] >> 9 & 1) == quiet) {
                sum = fp_convert(FP_SINGLE, FP_HALF, v[i], st);
                goto add;
            }
    for (unsigned i = 0; i < 4; i++) {
        if (st->fz16 && !(v[i] & 0x7c00))
            v[i] &= 0x8000;
        d[i] = fp_convert(FP_DOUBLE, FP_HALF, v[i], st);
    }
    /* A product is exact. Rounding their sum to odd does not disturb the next rounding. */
    p = fp_mul(FP_DOUBLE, d[0], d[2], st);
    zeros = !(p << 1) && (!(d[1] << 1) || !(d[3] << 1));
    st->rm = RM_ODD;
    sum = fp_muladd(FP_DOUBLE, p, d[1], d[3], st);
    st->rm = rm;
    if (rm == RM_MINUS && !(sum << 1) && !(zeros && !(p >> 63) && !((d[1] ^ d[3]) >> 63)))
        sum = 1ull << 63;
    sum = fp_convert(FP_SINGLE, FP_DOUBLE, sum, st);
add:
    st->ahp = ahp;
    return fp_add(FP_SINGLE, acc, sum, st);
}

uint64_t fp_recps(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st)
{
    return step(f, a, b, false, st);
}

uint64_t fp_rsqrts(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st)
{
    return step(f, a, b, true, st);
}

/* Ordering of two non-NaN values. */
static enum fp_order order(struct num a, struct num b)
{
    int mag;

    if (a.cls == ZERO && b.cls == ZERO)
        return FP_EQ;
    if (a.cls == ZERO)
        return b.sign ? FP_GT : FP_LT;
    if (b.cls == ZERO)
        return a.sign ? FP_LT : FP_GT;
    if (a.sign != b.sign)
        return a.sign ? FP_LT : FP_GT;
    if (a.cls != b.cls)
        mag = a.cls == INF ? 1 : -1;
    else if (a.cls == INF)
        mag = 0;
    else if (a.exp != b.exp)
        mag = a.exp > b.exp ? 1 : -1;
    else
        mag = (a.sig > b.sig) - (a.sig < b.sig);
    if (!mag)
        return FP_EQ;
    return (mag > 0) != a.sign ? FP_GT : FP_LT;
}

enum fp_order fp_compare(enum fp_format f, uint64_t a, uint64_t b, bool signal_qnan,
                         struct fp_state *st)
{
    struct num na = unpack(f, a, st), nb = unpack(f, b, st);

    if (is_nan(na) || is_nan(nb)) {
        if (signal_qnan || na.cls == SNAN || nb.cls == SNAN)
            st->flags |= FPSR_IOC;
        return FP_UNORDERED;
    }
    return order(na, nb);
}

static uint64_t minmax(enum fp_format f, uint64_t a, uint64_t b, bool max, bool number,
                       struct fp_state *st)
{
    struct num na = unpack(f, a, st), nb = unpack(f, b, st), n;
    uint64_t r;
    enum fp_order o;

    if (number && na.cls == QNAN && !is_nan(nb)) {
        n = nb;
    } else if (number && nb.cls == QNAN && !is_nan(na)) {
        n = na;
    } else if (nans2(f, a, na, b, nb, st, &r)) {
        return r;
    } else {
        o = order(na, nb);
        if (o == FP_EQ && na.cls == ZERO)
            n = (na.sign == max) ? nb : na;     /* -0 < +0 */
        else
            n = (o == FP_GT) == max ? na : nb;
    }
    if (n.cls == ZERO)
        return zero(f, n.sign);
    if (n.cls == INF)
        return inf(f, n.sign);
    return round_pack(f, n.sign, n.exp, n.sig, false, st);
}

uint64_t fp_max(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st)
{
    return minmax(f, a, b, true, false, st);
}

uint64_t fp_min(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st)
{
    return minmax(f, a, b, false, false, st);
}

uint64_t fp_maxnm(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st)
{
    return minmax(f, a, b, true, true, st);
}

uint64_t fp_minnm(enum fp_format f, uint64_t a, uint64_t b, struct fp_state *st)
{
    return minmax(f, a, b, false, true, st);
}

uint64_t fp_convert(enum fp_format to, enum fp_format from, uint64_t a, struct fp_state *st)
{
    struct num n = unpack_ex(from, a, st, true);
    bool ahp = to == FP_HALF && st->ahp;

    if (is_nan(n)) {
        uint64_t payload = a << (64 - fmts[from].fbits), r;

        if (n.cls == SNAN || ahp)
            st->flags |= FPSR_IOC;
        if (ahp)
            return zero(to, n.sign);
        if (st->dn)
            return default_nan(to);
        r = payload >> (64 - fmts[to].fbits) | 1ull << (fmts[to].fbits - 1);
        return inf(to, n.sign) | r;
    }
    if (n.cls == INF) {
        if (ahp) {
            st->flags |= FPSR_IOC;
            return zero(to, n.sign) | (sign_bit(to) - 1);
        }
        return inf(to, n.sign);
    }
    if (n.cls == ZERO)
        return zero(to, n.sign);
    return round_ex(to, n.sign, n.exp, n.sig, false, st->rm, st, true);
}

/* Magnitude rounded to an integer; *big when it does not fit in 64 bits. */
static uint64_t to_integer(struct num n, enum fp_round rm, bool *big, bool *inexact)
{
    uint64_t v, rem;

    *big = *inexact = false;
    if (n.cls == ZERO)
        return 0;
    if (n.cls == INF || n.exp > 63) {
        *big = true;
        return 0;
    }
    if (n.exp == 63)
        return n.sig;
    if (n.exp >= 0) {
        v = n.sig >> (63 - n.exp);
        rem = n.sig << (n.exp + 1);
    } else {
        v = 0;
        rem = n.exp == -1 ? n.sig : 1;      /* a half or more, or below it */
    }
    *inexact = rem != 0;
    if (round_up(rm, n.sign, v & 1, rem))
        v++;
    return v;
}

uint64_t fp_to_int(enum fp_format f, uint64_t a, unsigned fbits, unsigned width,
                   bool is_unsigned, enum fp_round rm, struct fp_state *st)
{
    struct num n = unpack(f, a, st);
    uint64_t v, limit, mask = width == 64 ? ~0ull : (1ull << width) - 1;
    bool big, inexact;

    if (is_nan(n)) {
        st->flags |= FPSR_IOC;
        return 0;
    }
    if (n.cls == NUM)
        n.exp += (int)fbits;
    v = to_integer(n, rm, &big, &inexact);
    if (is_unsigned)
        limit = n.sign ? 0 : mask;
    else
        limit = (mask >> 1) + n.sign;
    if (big || v > limit) {
        st->flags |= FPSR_IOC;
        v = limit;
    } else if (inexact) {
        st->flags |= FPSR_IXC;
    }
    return (n.sign ? -v : v) & mask;
}

uint64_t fp_from_int(enum fp_format f, uint64_t v, unsigned fbits, unsigned width,
                     bool is_unsigned, struct fp_state *st)
{
    bool sign = false;
    int shift;

    if (width < 64)
        v = is_unsigned ? v & ((1ull << width) - 1)
                        : (uint64_t)((int64_t)(v << (64 - width)) >> (64 - width));
    if (!is_unsigned && v >> 63) {
        sign = true;
        v = -v;
    }
    if (!v)
        return 0;
    shift = __builtin_clzll(v);
    return round_pack(f, sign, 63 - shift - (int)fbits, v << shift, false, st);
}

/* An integer magnitude back to floating point; always exact. */
static uint64_t pack_integer(enum fp_format f, bool sign, uint64_t v)
{
    int shift = __builtin_clzll(v);
    struct fp_state exact = { 0 };

    return round_pack(f, sign, 63 - shift, v << shift, false, &exact);
}

uint64_t fp_round_int(enum fp_format f, uint64_t a, enum fp_round rm, bool exact,
                      struct fp_state *st)
{
    struct num n = unpack(f, a, st);
    bool big, inexact;
    uint64_t v;

    if (is_nan(n))
        return process_nan(f, a, n.cls, st);
    if (n.cls == INF)
        return inf(f, n.sign);
    if (n.cls == ZERO)
        return zero(f, n.sign);
    if (n.exp >= fmts[f].fbits)
        return a;                           /* already integral */
    v = to_integer(n, rm, &big, &inexact);
    if (inexact && exact)
        st->flags |= FPSR_IXC;
    return v ? pack_integer(f, n.sign, v) : zero(f, n.sign);
}

uint64_t fp_round_int_n(enum fp_format f, uint64_t a, enum fp_round rm, unsigned bits,
                        struct fp_state *st)
{
    struct num n = unpack(f, a, st);
    bool big, inexact;
    uint64_t v;

    if (n.cls == ZERO)
        return zero(f, n.sign);
    v = is_nan(n) ? 0 : to_integer(n, rm, &big, &inexact);
    if (is_nan(n) || big || v > (1ull << (bits - 1)) - !n.sign) {
        /* Out of range: the most negative integer. */
        st->flags |= FPSR_IOC;
        return pack_integer(f, true, 1ull << (bits - 1));
    }
    if (inexact)
        st->flags |= FPSR_IXC;
    return v ? pack_integer(f, n.sign, v) : zero(f, n.sign);
}

uint32_t fp_to_int_js(uint64_t a, bool *z, struct fp_state *st)
{
    struct num n = unpack(FP_DOUBLE, a, st);
    bool inexact = false;
    uint64_t v = 0;

    *z = false;
    if (is_nan(n) || n.cls == INF) {
        st->flags |= FPSR_IOC;
        return 0;
    }
    if (n.cls == ZERO) {
        *z = !n.sign && !(a << 1);
        return 0;
    }
    if (n.exp > 63) {                       /* only the low 32 bits matter */
        v = n.exp - 63 < 64 ? n.sig << (n.exp - 63) : 0;
        st->flags |= FPSR_IOC;
        return (uint32_t)(n.sign ? -v : v);
    }
    if (n.exp >= 0) {
        v = n.sig >> (63 - n.exp);
        inexact = n.exp < 63 && n.sig << (n.exp + 1);
    } else {
        inexact = true;
    }
    if (v > 0x7fffffffull + n.sign)
        st->flags |= FPSR_IOC;
    else if (inexact)
        st->flags |= FPSR_IXC;
    else
        *z = true;
    return (uint32_t)(n.sign ? -v : v);
}

/* a in [256, 512): the 9-bit reciprocal estimate, in [256, 512). */
static unsigned recip_estimate(unsigned a)
{
    unsigned b;

    a = a * 2 + 1;
    b = (1u << 19) / a;
    return (b + 1) / 2;
}

/* a in [128, 512): the 9-bit reciprocal square root estimate. */
static unsigned recip_sqrt_estimate(unsigned a)
{
    unsigned b = 512;

    if (a < 256)
        a = a * 2 + 1;
    else
        a = ((a >> 1) << 1) * 2 + 2;
    while (a * (b + 1) * (b + 1) < 1u << 28)
        b++;
    return (b + 1) / 2;
}

uint64_t fp_recpe(enum fp_format f, uint64_t a, struct fp_state *st)
{
    struct num n = unpack(f, a, st);
    int fbits = fmts[f].fbits, bias = fmts[f].bias, exp;
    uint64_t frac;

    if (is_nan(n))
        return process_nan(f, a, n.cls, st);
    if (n.cls == INF)
        return zero(f, n.sign);
    if (n.cls == ZERO) {
        st->flags |= FPSR_DZC;
        return inf(f, n.sign);
    }
    if (n.exp < -bias - 1) {                /* the reciprocal overflows */
        st->flags |= FPSR_OFC | FPSR_IXC;
        if (st->rm == RM_NEAREST || (st->rm == RM_PLUS && !n.sign) ||
            (st->rm == RM_MINUS && n.sign))
            return inf(f, n.sign);
        return max_normal(f, n.sign);
    }
    if (flushes(f, st) && n.exp >= bias - 1) {
        st->flags |= FPSR_UFC;              /* the result would be subnormal */
        return zero(f, n.sign);
    }
    /* 52-bit fraction whose top 8 bits come from the estimate. */
    frac = (uint64_t)(recip_estimate((unsigned)(n.sig >> 55)) & 0xff) << 44;
    exp = bias - 1 - n.exp;
    if (exp == 0) {
        frac = 1ull << 51 | frac >> 1;
    } else if (exp == -1) {
        frac = 1ull << 50 | frac >> 2;
        exp = 0;
    }
    return zero(f, n.sign) | (uint64_t)exp << fbits | frac >> (52 - fbits);
}

uint64_t fp_rsqrte(enum fp_format f, uint64_t a, struct fp_state *st)
{
    struct num n = unpack(f, a, st);
    int fbits = fmts[f].fbits, bias = fmts[f].bias;
    unsigned scaled, est;
    int biased;

    if (is_nan(n))
        return process_nan(f, a, n.cls, st);
    if (n.cls == ZERO) {
        st->flags |= FPSR_DZC;
        return inf(f, n.sign);
    }
    if (n.sign)
        return invalid(f, st);
    if (n.cls == INF)
        return 0;
    biased = n.exp + bias;
    /* Even biased exponents use 9 bits of significand, odd ones use 8. */
    scaled = biased & 1 ? (unsigned)(n.sig >> 56) : (unsigned)(n.sig >> 55);
    est = recip_sqrt_estimate(scaled);
    return (uint64_t)((3 * bias - 1 - biased) >> 1) << fbits |
           (uint64_t)(est & 0xff) << (fbits - 8);
}

uint64_t fp_recpx(enum fp_format f, uint64_t a, struct fp_state *st)
{
    struct num n = unpack(f, a, st);
    int fbits = fmts[f].fbits;
    uint64_t emask = (1ull << fmts[f].ebits) - 1, e = a >> fbits & emask;

    if (is_nan(n))
        return process_nan(f, a, n.cls, st);
    e = e ? ~e & emask : emask - 1;
    return zero(f, n.sign) | e << fbits;
}

uint64_t fp_scale(enum fp_format f, uint64_t a, int64_t n, struct fp_state *st)
{
    struct num v = unpack(f, a, st);

    if (is_nan(v))
        return process_nan(f, a, v.cls, st);
    if (v.cls == ZERO)
        return zero(f, v.sign);
    if (v.cls == INF)
        return inf(f, v.sign);
    n = n > 8192 ? 8192 : n < -8192 ? -8192 : n;
    return round_pack(f, v.sign, v.exp + (int)n, v.sig, false, st);
}

uint64_t fp_logb(enum fp_format f, uint64_t a, struct fp_state *st)
{
    struct num v = unpack(f, a, st);
    uint64_t mask = sign_bit(f) | (sign_bit(f) - 1);

    if (v.cls == INF)
        return sign_bit(f) - 1;
    if (v.cls != NUM) {
        st->flags |= FPSR_IOC;
        return sign_bit(f);
    }
    return (uint64_t)(int64_t)v.exp & mask;
}

uint32_t fp_urecpe(uint32_t a)
{
    return a >> 31 ? recip_estimate(a >> 23) << 23 : 0xffffffffu;
}

uint32_t fp_ursqrte(uint32_t a)
{
    return a >> 30 ? recip_sqrt_estimate(a >> 23) << 23 : 0xffffffffu;
}

uint64_t fp_expand_imm(enum fp_format f, unsigned imm8)
{
    int ebits = fmts[f].ebits, fbits = fmts[f].fbits;
    uint64_t b = imm8 >> 6 & 1;
    uint64_t exp = (b ^ 1) << (ebits - 1) | (b ? ((1ull << (ebits - 3)) - 1) << 2 : 0) |
                   (imm8 >> 4 & 3);

    return zero(f, imm8 >> 7) | exp << fbits | (uint64_t)(imm8 & 0xf) << (fbits - 4);
}
