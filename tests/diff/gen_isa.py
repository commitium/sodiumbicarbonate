#!/usr/bin/env python3
"""Exercise every supported A64 encoding from the generated table.

Writes an assembly file that includes isa_runner.S and lists random instances
of each encoding. g6emu and QEMU must print the same checksums. Encodings that
change control flow or privileged state are left to other tests.
"""
import argparse
import random
import re

VL = 16                 # bytes in a vector
SCRATCH_MID = 32 * VL   # of the scratch buffer (isa_runner.S)
NO_REG = 99

# Not data processing or memory access: covered by the system tests and Linux.
# LDGM and STGM: how many tags they handle is up to the core.
SKIP = re.compile(r"^(LDGM|STGM|B|BC|BL|BR|BLR|RET|CBN?Z|TBN?Z|ERET|SVC|HVC|SMC|HLT|BRK|DCPS\d|DRPS|MSR|"
                  r"MRS|SYSL?|HINT|WF[EI]T?|YIELD|SEVL?|ESB|TSB|CSDB|PSB|CLRBHB|TCANCEL|"
                  r"NOP|DGH|UDF|BTI|SMSTART|BL?RA[AB]Z?|E?RETA[AB]|GCS\w*|STSHH|SHUH|CHKFEAT)_")


def load_table(path):
    rows = []
    for line in open(path):
        m = re.match(r'ROW\((0x\w+), (0x\w+), (0x\w+), "(\w+)", "([^"]*)"(.*)\)$', line)
        if m:
            ex = [tuple(int(v, 16) for v in p)
                  for p in re.findall(r"\{(0x\w+), (0x\w+)\}", m[6])]
            rows.append((int(m[1], 16), int(m[2], 16), m[4], m[5].split(), ex, int(m[3], 16)))
    return rows


def load_features(path):
    text = open(path).read()
    body = text[text.index("features[] = {"):]
    return set(re.findall(r'"(FEAT_\w+)"', body[:body.index("};")]))


def supported(terms, features):
    return all(any(all(f in features for f in alt.split("&")) for alt in t.split("|"))
               for t in terms)


def lookup(rows, insn):
    for row in rows:
        if insn & row[0] == row[1] and not any(insn & m == v for m, v in row[4]):
            return row
    return None


def bits(v, hi, lo):
    return v >> lo & (1 << (hi - lo + 1)) - 1


class Memory:
    """Per-instruction register constraints for loads and stores."""

    def __init__(self, r):
        self.r = r

    def fix(self, insn):
        """Return (insn, [(reg, value)...]) or None to try again.

        Values are offsets from the scratch buffer when given as ("ptr", n).
        """
        r = self.r
        rt, rn, rt2, rs = bits(insn, 4, 0), bits(insn, 9, 5), bits(insn, 14, 10), bits(insn, 20, 16)
        simd = bits(insn, 26, 26)
        align = r.choice([1, 1, 1, 0]) and 16 or r.choice([1, 2, 4, 8])
        base = ("ptr", SCRATCH_MID + r.randrange(-4, 4) * align)
        if insn & 0x3b200c00 == 0x19000400 and insn >> 30 == 0:      # MOPS
            if len({rt, rn, rs}) < 3 or 31 in (rt, rn, rs):
                return None
            return self.mops(insn, rt, rn, rs)
        if insn & 0x3b000000 == 0x18000000:                          # literal
            return insn, []
        if rn == 31:
            base = ("ptr", SCRATCH_MID)
        if insn & 0x3a000000 == 0x28000000:                          # pairs
            if rt == rt2 or (not simd and bits(insn, 23, 23) and rn in (rt, rt2)):
                return None
            if not simd and bits(insn, 24, 24) and bits(insn, 23, 23) and rn in (rt, rt2):
                return None
            return insn, [(rn, base)]
        if insn & 0x3b200c00 == 0x38200800:                          # register offset
            if rs == rn:
                return None
            scale = insn >> 30
            if simd and bits(insn, 23, 23):
                scale = 4
            offset = r.randrange(-8, 8) * align
            if bits(insn, 12, 12):
                offset = r.randrange(-8, 8)
            if bits(insn, 15, 13) == 2:
                offset = abs(offset)
            elif bits(insn, 15, 13) == 6:
                offset = offset & 0xffffffff | r.getrandbits(32) << 32
            return insn, [(rn, base), (rs, offset & 2**64 - 1)]
        if insn & 0x3b000000 == 0x39000000:                          # unsigned offset
            scale = insn >> 30
            if simd and bits(insn, 23, 23):
                scale = 4
            offset = bits(insn, 21, 10) << scale
            return insn, [(rn, ("ptr", SCRATCH_MID - offset if rn != 31 or offset % 16 == 0
                                else SCRATCH_MID - offset // 16 * 16))]
        if insn & 0xff200c00 == 0xf8200c00 and rt == rn:             # LDRAA with writeback
            return None
        if insn & 0x3b200000 == 0x38000000 and bits(insn, 10, 10):   # pre/post index
            if not simd and rt == rn:
                return None
            return insn, [(rn, base)]
        if insn & 0x3f000000 == 0x08000000:                          # exclusive group
            o2, load, o1 = bits(insn, 23, 23), bits(insn, 22, 22), bits(insn, 21, 21)
            if not o2 and not load and (rs in (rt, rn) or (o1 and rs == rt2)):
                return None
            if o1 and load and not o2 and rt == rt2:
                return None
            if o1 and not o2 and insn >> 31 == 0 and (rs | rt) & 1:
                return None
            return insn, [(rn, ("ptr", SCRATCH_MID + 16 * r.randrange(4)))]
        if insn & 0xbe000000 == 0x0c000000 and bits(insn, 23, 23) and rs != 31:
            if rs == rn:
                return None
            return insn, [(rn, base), (rs, r.randrange(256))]
        return insn, [(rn, base)]

    def sve(self, insn, name):
        """The same for SVE, where addresses can be in vectors."""
        r = self.r
        rn, rm = bits(insn, 9, 5), bits(insn, 20, 16)
        op, form = name.split("_", 1)
        if form == "za_ri_":
            return insn, [(rn, ("ptr", SCRATCH_MID - VL * bits(insn, 3, 0)))]
        if form == "zt_br_":
            return insn, [(rn, ("ptr", SCRATCH_MID))]
        if op.startswith("prf"):
            return insn, []
        if op in ("ldr", "str"):
            imm = bits(insn, 21, 16) << 3 | bits(insn, 12, 10)
            imm -= (imm & 256) * 2
            return insn, [(rn, ("ptr", SCRATCH_MID - imm * (VL if form[0] == "z" else VL // 8) & ~15))]
        size = 1 << "bhwdq".index(op[-1])
        align = r.choice([size, size, 1, 16])
        base = ("ptr", SCRATCH_MID + (r.randrange(-4, 4) * align if rn != 31 else 0))
        if form.startswith("z_p_bi"):
            if re.match("ld1r[^q]", op):
                return insn, [(rn, ("ptr", base[1] - (bits(insn, 21, 16) << "bhwd".index(op[-1]))))]
            regs = int(op[2]) if op[2] in "234" else 1
            imm = (bits(insn, 19, 16) ^ 8) - 8
            base = ("ptr", base[1] - imm * VL // 2 * regs)
            return insn, [(rn, base)]
        if form.startswith("mz") and "_bi_" in form:
            imm = (bits(insn, 19, 16) ^ 8) - 8
            regs = 4 if form[-1] == "4" else 2
            return insn, [(rn, ("ptr", base[1] - imm * VL * regs))]
        if form.startswith("z_p_br") or form.startswith("mz") or form == "za_p_rrr_":
            if rm == rn:
                return None
            return insn, [(rn, base), (rm, r.randrange(-8, 8) & 2**64 - 1)]
        if form.startswith("z_p_bz"):
            top = [32, 256 // size][form.endswith("_scaled")]
            if "x32" not in form:
                return insn, [(rn, base)] + [
                    (32 + 2 * rm + i, r.randrange(-top, top) & 2**64 - 1) for i in range(2)]
            low = -top if insn >> (14 if op[0] == "s" else 22) & 1 else 0
            words = [r.randrange(low, top) & 2**32 - 1 for _ in range(4)]
            if "_d_" in form:
                words[1], words[3] = r.getrandbits(32), r.getrandbits(32)
            return insn, [(rn, base)] + [
                (32 + 2 * rm + i, words[2 * i] | words[2 * i + 1] << 32) for i in range(2)]
        # vector bases: z_p_ai_{s,d}, z_p_ar_{s_x32,d_64}_unscaled
        at = [SCRATCH_MID + r.randrange(-16, 16) * align for _ in range(4)]
        if form[7] == "s":
            regs = [(32 + 2 * rn + i, ("words", at[2 * i], at[2 * i + 1])) for i in range(2)]
        else:
            regs = [(32 + 2 * rn + i, ("ptr", at[i])) for i in range(2)]
        if form.startswith("z_p_ar") and rm != 31:
            regs.append((rm, r.randrange(-64, 64) & 2**64 - 1 if form[7] == "d" else
                         r.randrange(64)))
        return insn, regs

    def mops(self, insn, rd, rn, rs):
        """Each stage is run on its own with a state it can accept."""
        r = self.r
        op1, op2 = bits(insn, 23, 22), bits(insn, 15, 12)
        is_set = op1 == 3
        stage = op2 >> 2 if is_set else op1
        if stage < 2:
            return None                 # how the work is split is up to the core
        n = r.randrange(0, 16)
        d, s = r.randrange(0, 200), r.randrange(300, 500)
        if is_set and bits(insn, 26, 26):               # with tags
            n, d = n & 1 and 16, d & (r.randrange(8) and ~15 or ~7)
        regs = [(rd, ("ptr", d + n)), (rn, -n & 2**64 - 1)]
        if not is_set:
            regs.append((rs, ("ptr", s + n)))
        return insn, regs


def interesting(r):
    """64 bits holding values that matter to integer or FP instructions."""
    half = [0, 0x8000, 0x3c00, 0xbc00, 0x7c00, 0xfc00, 0x7e00, 0x7d01, 0x0001, 0x83ff, 0x0400,
            0x7bff, 0x4000, 0x3555, 0xffff, 0x7fff, 0x5640]
    single = [0, 0x80000000, 0x3f800000, 0xbf800000, 0x7f800000, 0xff800000, 0x7fc00000,
              0x7f800001, 1, 0x807fffff, 0x00800000, 0x7f7fffff, 0x3eaaaaab, 0x4f000000,
              0xcf000000, 0x5f000000, 0x33800000, 0x47800000, 0x7fffffff, 0xffffffff]
    double = [0, 1 << 63, 0x3ff0000000000000, 0xbff0000000000000, 0x7ff0000000000000,
              0xfff0000000000000, 0x7ff8000000000000, 0x7ff0000000000001, 1, 0x000fffffffffffff,
              0x0010000000000000, 0x7fefffffffffffff, 0x3fd5555555555555, 0x43e0000000000000,
              0xc3e0000000000000, 0x41f0000000000000, 2**64 - 1, 2**63 - 1]

    def near(bias, ebits, fbits):       # a random number of ordinary size
        e = bias + r.randrange(-fbits, fbits)
        return r.getrandbits(1) << (ebits + fbits) | e << fbits | r.getrandbits(fbits)

    k = r.randrange(8)
    if k == 0:
        return r.choice(double)
    if k == 1:
        return near(1023, 11, 52)
    if k == 2:
        return r.choice(single) << 32 | r.choice(single)
    if k == 3:
        return near(127, 8, 23) << 32 | near(127, 8, 23)
    if k == 4:
        return sum(r.choice(half) << 16 * i for i in range(4))
    if k == 5:
        return sum(near(15, 5, 10) << 16 * i for i in range(4))
    if k == 6:
        return sum(r.choice([0, 1, 0x7f, 0x80, 0xff, r.getrandbits(8)]) << 8 * i for i in range(8))
    return r.getrandbits(64)


def plain(r, double):
    """64 bits with one or two numbers of the kind that programs compute with."""
    def number(bias, ebits, fbits):
        k = r.randrange(40)
        if k == 0:
            return r.getrandbits(1) << (ebits + fbits)                  # 0
        if k == 1:                      # results may be too small or too large
            e = r.choice([1, 2, bias // 2, bias * 3 // 2, 2 * bias - 1, 2 * bias, bias - fbits])
        else:
            e = bias + r.randrange(-6, 7)
        fraction = r.getrandbits(fbits)
        if k % 3 == 0:                  # often exact, or equal to others
            fraction &= 7 << (fbits - 3)
            e = bias + r.randrange(-1, 2) if k > 1 else e
        return r.getrandbits(1) << (ebits + fbits) | e << fbits | fraction

    if double:
        return number(1023, 11, 52)
    return number(127, 8, 23) << 32 | number(127, 8, 23)


def predicate(r):
    """A bit for each byte of a vector; often all elements of some size."""
    p = r.choice([0xffff, 0x5555, 0x1111, 0x0101, r.getrandbits(16), r.getrandbits(16),
                  r.getrandbits(16) & r.getrandbits(16) & r.getrandbits(16)])
    return p if r.randrange(3) else p & 0xffff >> r.randrange(16)


def contiguous(name):
    """Is this an SVE or SME load or store with a scalar base and no vector of offsets?"""
    return bool(re.match("(ld|st)[^_]*_(z_p_b[ir]|mzx?_p|za_|zt_)", name))


def modes(r, row):
    """PSTATE.ZA and SM (times 2) for an instruction; mostly what it needs."""
    features = " ".join(row[3])
    if "FEAT_SME" in features and not re.search(r"FEAT_SVE2?\|", features):
        # QEMU has SVE2.1, which has some of them out of streaming mode.
        # It runs others that need the mode without it (SQRSHR and the like).
        streaming = "SVE" in features or "rshr" in row[2] or r.randrange(16) != 0
        return streaming * 2 | (r.randrange(16) != 0)
    # Later extensions that QEMU has make these legal in streaming mode.
    if re.match(r"([SU]CVTF|FCVT[A-Z]*)_asisd(misc|shf)|pmull[bt]_z_zz_q|aes|sm4e|rax1|compact|fexpa", row[2]):
        return r.randrange(2)
    return (r.randrange(4) == 0) * 2 | r.randrange(2)


def fpcr(r):
    if r.random() < 0.3:
        return 0
    return (r.getrandbits(2) << 22 | (r.random() < 0.3) << 24 | (r.random() < 0.3) << 25 |
            (r.random() < 0.2) << 26 | (r.random() < 0.3) << 19)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("table", help="src/cpu/a64_table.inc")
    p.add_argument("features", help="src/cpu/a64_table.c")
    p.add_argument("output")
    p.add_argument("--seed", type=int, default=1)
    p.add_argument("--count", type=int, default=8, help="instances per encoding")
    p.add_argument("--match", default="", help="only encodings whose name matches this regex")
    p.add_argument("--only", type=int, help="keep a single record and dump its whole state")
    p.add_argument("--list", action="store_true", help="print the index, word and name of each")
    p.add_argument("--plain", action="store_true", help="mostly ordinary floating-point numbers")
    p.add_argument("--vl", type=int, default=128, help="bits in a vector")
    args = p.parse_args()
    global VL, SCRATCH_MID
    VL = args.vl // 8
    SCRATCH_MID = 32 * VL

    r = random.Random(args.seed)
    rows, features = load_table(args.table), load_features(args.features)
    memory = Memory(r)

    def tagged(ptr):
        return ptr if len(ptr) == 3 else (*ptr, r.choice([0, 5, 5, 5, 5, 5, 5, 9]))

    records = []
    predicates = [[predicate(r) for _ in range(16)] for _ in range(32)]
    for row in rows:
        mask, value, name, terms, excludes, ones = row
        if not supported(terms, features) or SKIP.match(name):
            continue
        if not re.search(args.match, name):
            continue
        # QEMU keeps the rest of a longer Z register in SHLL and loads of one element of V.
        if VL > 16 and re.match("SHLL_|LD[1-4]_asisdlso", name):
            continue
        done = tries = 0
        while done < args.count and tries < 200:
            tries += 1
            insn = value | r.getrandbits(32) & ~mask | ones
            regs = []
            if lookup(rows, insn) is not row:
                continue
            if re.match("fsubr|fn?m(ad|sb)", name) and not insn >> 22 & 3:
                continue                # reserved, but QEMU has a BFloat16 form
            sve = insn >> 25 & 7 in (0, 2) and re.match("ld|st|prf", name)
            if insn >> 25 & 5 == 4 or sve:          # loads and stores
                fixed = memory.sve(insn, name) if sve else memory.fix(insn)
                if fixed is None:
                    continue
                insn, regs = fixed
            # QEMU does not check the tags of LDAPUR and STLUR. CPY*T has a permission
            # fault too, and either may be reported.
            if re.match("LDAPUR|STLUR|CPYF?E[RW]?T", name):
                regs = [(reg, (*v, 0)) if isinstance(v, tuple) else (reg, v) for reg, v in regs]
            # QEMU checks the tag of the base address for each element of a contiguous SVE
            # access, so there all tags are the same.
            if contiguous(name):
                regs = [(reg, (*v, 5)) if isinstance(v, tuple) else (reg, v) for reg, v in regs]
            regs = [(reg, tagged(v) if isinstance(v, tuple) else v) for reg, v in regs]
            regs += [(NO_REG, 0)] * (3 - len(regs))
            chosen = r.randrange(32)
            # QEMU's loads that suppress faults return only zeros if the first active
            # element is in the upper half of the vector.
            if re.match("ld[nf]f", name) and contiguous(name):
                first = 8 >> "8136".index(name[name.rindex("_") + 2])
                step = 8 // first
                pg = predicates[chosen][bits(insn, 12, 10)]
                if not any(pg >> i * step & 1 for i in range(first)):
                    continue
            # QEMU leaves elements after the last active one alone when it loads a
            # vertical slice of ZA, instead of zeroing them.
            if re.match("ld1._za", name) and bits(insn, 15, 15):
                pg = predicates[chosen][(bits(insn, 12, 10) + VL // 16 - 1) % 16]
                if not pg >> (16 - (1 << "bhwdq".index(name[3]))) & 1:
                    continue
            fp, mode = fpcr(r), modes(r, row)
            if args.plain and r.randrange(8):
                fp &= ~(3 << 22)        # round to nearest
                mode &= 1
            records.append((insn, fp, chosen, regs, name, mode))
            done += 1
        if not done and not re.match("(CPYF?|SET)[PM]", name):      # tests/asm/mops.S
            raise SystemExit(f"no usable instances of {name}")

    if args.list:
        for i, rec in enumerate(records):
            print(i, f"{rec[0]:08x}", rec[4])
    if args.only is not None:
        records = [records[args.only]]

    def quad(v):
        """A value, or a pointer that usually has the right tag (see isa_runner.S)."""
        if not isinstance(v, tuple):
            return f".quad {v:#x}"
        if v[0] == "words":
            return f".word scratch + {v[1]}, scratch + {v[2]}"
        return f".quad scratch + {v[1] + (v[2] << 56)}"

    with open(args.output, "w") as f:
        f.write(f"    .equ VL, {VL}\n    .equ DUMP, {int(args.only is not None)}\n    .include \"isa_runner.S\"\n")
        f.write("records:\n")
        for insn, fp, s, regs, name, mode in records:
            # A failed tag check of CAS is a write in QEMU, unlike other atomics, and one
            # of an SVE store is a read.
            ignored = bool(re.match("CAS|st", name)) << 6 | contiguous(name) << 31 | mode << 29
            f.write(f"    .word {insn:#x}, {fp:#x}, {s}, {ignored}   // {name}\n")
            for reg, v in regs:
                f.write(f"    .quad {reg}\n    {quad(v)}\n")
        f.write("records_end:\n    .balign 16\nsets:\n")
        for i in range(32):
            values = [interesting(r) for _ in range(31)]
            for v in values:
                f.write(f"    .quad {v:#x}\n")
            f.write(f"    {quad(tagged(('ptr', SCRATCH_MID)))}\n")
            for _ in range(64):
                f.write(f"    .quad {plain(r, i % 2) if args.plain else interesting(r):#x}\n")
            f.write(f"    .quad {r.getrandbits(4) << 28:#x}, 0\n")
            for p in predicates[i]:
                f.write(f"    .hword {p:#x}\n")
            f.write(f"    .hword {0xffff >> r.choice([0, 0, r.randrange(17)]):#x}\n    .balign 16\n")
        f.write("pattern:\n")
        for _ in range(8 * VL + 4):
            f.write(f"    .quad {interesting(r):#x}\n")


if __name__ == "__main__":
    main()
