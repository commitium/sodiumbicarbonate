#!/usr/bin/env python3
"""Exercise every supported A64 encoding from the generated table.

Writes an assembly file that includes isa_runner.S and lists random instances
of each encoding. g6emu and QEMU must print the same checksums. Encodings that
change control flow or privileged state are left to other tests.
"""
import argparse
import random
import re

SCRATCH_MID = 512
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
    args = p.parse_args()

    r = random.Random(args.seed)
    rows, features = load_table(args.table), load_features(args.features)
    memory = Memory(r)

    def tagged(ptr):
        return ptr if len(ptr) == 3 else (*ptr, r.choice([0, 5, 5, 5, 5, 5, 5, 9]))

    records = []
    for row in rows:
        mask, value, name, terms, excludes, ones = row
        if not supported(terms, features) or SKIP.match(name):
            continue
        if not re.search(args.match, name):
            continue
        done = tries = 0
        while done < args.count and tries < 200:
            tries += 1
            insn = value | r.getrandbits(32) & ~mask | ones
            regs = []
            if lookup(rows, insn) is not row:
                continue
            if insn >> 25 & 5 == 4:                 # loads and stores
                fixed = memory.fix(insn)
                if fixed is None:
                    continue
                insn, regs = fixed
            # QEMU does not check the tags of LDAPUR and STLUR. CPY*T has a permission
            # fault too, and either may be reported.
            if re.match("LDAPUR|STLUR|CPYF?E[RW]?T", name):
                regs = [(reg, (*v, 0)) if isinstance(v, tuple) else (reg, v) for reg, v in regs]
            regs = [(reg, tagged(v) if isinstance(v, tuple) else v) for reg, v in regs]
            regs += [(NO_REG, 0)] * (3 - len(regs))
            records.append((insn, fpcr(r), r.randrange(32), regs, name))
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
            return f"{v:#x}"
        return f"scratch + {v[1] + (v[2] << 56)}"

    with open(args.output, "w") as f:
        f.write(f"    .equ DUMP, {int(args.only is not None)}\n    .include \"isa_runner.S\"\n")
        f.write("records:\n")
        for insn, fp, s, regs, name in records:
            # A failed tag check of CAS is a write in QEMU, unlike other atomics.
            ignored = name.startswith("CAS") << 6
            f.write(f"    .word {insn:#x}, {fp:#x}, {s}, {ignored}   // {name}\n")
            for reg, v in regs:
                f.write(f"    .quad {reg}, {quad(v)}\n")
        f.write("records_end:\n    .balign 16\nsets:\n")
        for _ in range(32):
            values = [interesting(r) for _ in range(31)]
            for v in values:
                f.write(f"    .quad {v:#x}\n")
            f.write(f"    .quad {quad(tagged(('ptr', SCRATCH_MID)))}\n")
            for _ in range(64):
                f.write(f"    .quad {interesting(r):#x}\n")
            f.write(f"    .quad {r.getrandbits(4) << 28:#x}, 0\n")
        f.write("pattern:\n")
        for _ in range(128):
            f.write(f"    .quad {interesting(r):#x}\n")


if __name__ == "__main__":
    main()
