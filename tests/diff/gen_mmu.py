#!/usr/bin/env python3
"""Random translation tables and addresses to probe, for mmu_runner.S."""
import argparse
import random

TABLES, TABLE_STEP = 0x48000000, 0x10000
FILL, FILL_SIZE = 0x44000000, 0x400000
RAM = 0x40000000


def ones(n):
    return (1 << n) - 1


class Tables:
    """One configuration's table memory, as a list of descriptor writes."""

    def __init__(self, r):
        self.r = r
        self.next = TABLES
        self.mem = {}

    def alloc(self):
        page = self.next
        self.next += TABLE_STEP
        assert self.next <= TABLES + 0x400000
        return page

    def full(self):
        return self.next > TABLES + 0x400000 - 4 * TABLE_STEP


class Stage1:
    def __init__(self, r, t, gran, tsz, dev_pa, hd):
        self.hd = hd
        self.r, self.t, self.gran, self.bits = r, t, gran, 64 - tsz
        self.stride = gran - 3
        self.start = 4 - (self.bits - gran + self.stride - 1) // self.stride
        self.root = t.alloc()
        self.dev_pa = dev_pa
        self.vas = []

    def shift(self, level):
        return self.gran + self.stride * (3 - level)

    def leaf(self, pa, level):
        r = self.r
        d = pa | (3 if level == 3 else 1)
        d |= r.choice([0, 1, 1, 1, 2, 3, 7]) << 2 | r.getrandbits(2) << 6 | r.getrandbits(2) << 8
        d |= (r.random() < 0.85) << 10 | r.getrandbits(1) << 11
        d |= (r.random() < 0.4) << 51 | (r.random() < 0.3) << 53 | (r.random() < 0.3) << 54
        d |= r.getrandbits(4) << 55
        if self.hd and d >> 51 & 1:
            # QEMU executes clean pages that dirty state makes writable; the
            # Arm ARM's pseudocode does not.
            d |= 3 << 53
        if self.dev_pa and r.random() < 0.1:
            d |= 1 << r.choice([33, 41, 47])        # beyond some output sizes
        return d

    def add(self):
        """Map (perhaps) one address and return it."""
        r = self.r
        block_levels = {12: [1, 2], 14: [2], 16: [2]}[self.gran]
        leaf = r.choice([3, 3, 3] + block_levels)
        leaf = max(leaf, self.start)
        if leaf < 3 and leaf not in block_levels:
            leaf = 3
        stop = r.randrange(self.start, leaf + 1) if r.random() < 0.12 else None
        shift = self.shift(leaf)
        target = FILL + r.randrange(FILL_SIZE) & ~7
        upper = r.getrandbits(self.bits)
        if self.vas and r.random() < 0.6:           # share tables with an earlier one
            level = r.randrange(self.start, 4)
            keep = self.shift(level)
            upper = r.choice(self.vas) >> keep << keep | upper & ones(keep)
        va = upper & ones(self.bits) & ~ones(shift) | target & ones(shift)
        table = self.root
        for level in range(self.start, 4):
            slot = table + (va >> self.shift(level) & ones(self.stride)) * 8
            old = self.t.mem.get(slot)
            if old is not None:
                if level == 3 or old & 3 != 3:
                    break
                table = old & ones(48) & ~ones(self.gran)
                continue
            if level == stop:
                # Invalid, or the reserved encoding of level 3.
                self.t.mem[slot] = r.getrandbits(64) & ~3 | r.choice([0, 2, int(level == 3)])
                break
            if level == leaf:
                self.t.mem[slot] = self.leaf(target & ~ones(shift), level)
                break
            if self.t.full():
                break
            new = self.t.alloc()
            d = new | 3
            for bit in (59, 60, 61, 62):
                d |= (r.random() < 0.12) << bit
            self.t.mem[slot] = d
            table = new
        self.vas.append(va)
        return va


def stage2(r, t, fwb):
    """Identity map with random attributes on the fill and table pages."""
    def block(pa, kind=1):
        return pa | 1 << 10 | 3 << 6 | 0xf << 2 | 3 << 8 | kind

    root, l2 = t.alloc(), t.alloc()
    t.mem[root] = 1 << 10 | 3 << 6 | 1                  # Device below 1 GB
    t.mem[root + 8] = l2 | 3
    for i in range(512):
        t.mem[l2 + 8 * i] = block(RAM + (i << 21))
    for base, bad in ((FILL, 1.0), (TABLES, 0.02)):
        for k in range(2):
            l3 = t.alloc()
            t.mem[l2 + 8 * ((base - RAM >> 21) + k)] = l3 | 3
            for i in range(512):
                pa = base + (k << 21) + (i << 12)
                d = block(pa, 3)
                if base == TABLES and pa & 0xffff == 0 and r.random() < bad:
                    d &= ~(r.choice([1, 1 << 10, 1 << 6, 1 << 7]))
                elif base == FILL and r.random() < 0.6:
                    d = pa | (0 if r.random() < 0.08 else 3) | r.choice([15, 15, 15, 5, 0, 0 if fwb else 1]) << 2
                    d |= r.choice([0, 1, 2, 3, 3, 3]) << 6 | r.getrandbits(2) << 8
                    d |= (r.random() < 0.85) << 10 | (r.random() < 0.4) << 51
                    d |= r.choice([0, 0, 0, 1, 2, 3]) << 53
                t.mem[l3 + 8 * i] = d
    return root


def main():
    p = argparse.ArgumentParser()
    p.add_argument("output")
    p.add_argument("--seed", type=int, default=1)
    p.add_argument("--configs", type=int, default=40)
    p.add_argument("--probes", type=int, default=30)
    p.add_argument("--only", help="CONFIG:PROBE, dumping every recorded value")
    p.add_argument("--stage2", type=int, choices=(0, 1), help="force stage 2 off or on")
    args = p.parse_args()
    r = random.Random(args.seed)
    only = tuple(int(v) for v in args.only.split(":")) if args.only else None

    out = [f"    .equ DUMP, {int(bool(only))}", '    .include "mmu_runner.S"', "configs:"]
    for c in range(args.configs):
        t = Tables(r)
        upper = r.random() < 0.25
        s2 = r.random() < 0.5 if args.stage2 is None else bool(args.stage2)
        gran = r.choice([12, 12, 12, 14, 16])
        tsz = r.choice([16, 16, 25, 25, 32, r.randrange(16, 40)])
        ips = r.choice([5, 5, 5, 2, 0])
        fwb = r.getrandbits(1)
        vttbr = stage2(r, t, fwb) if s2 else 0
        ha = r.getrandbits(1)
        hd = ha & r.getrandbits(1)
        s1 = Stage1(r, t, gran, tsz, ips, hd)
        tcr = ips << 32 | ha << 39 | hd << 40 | r.getrandbits(2) << 37
        # Hierarchical permission disable, and E0PD in both halves.
        tcr |= (r.random() < 0.25) << 41 | (r.random() < 0.25) << 42
        tcr |= (r.random() < 0.15) << 55 | (r.random() < 0.15) << 56
        if upper:
            tcr |= tsz << 16 | {14: 1, 12: 2, 16: 3}[gran] << 30 | 25
            tcr |= (r.random() < 0.05) << 23
            ttbr0, ttbr1 = t.alloc(), s1.root
        else:
            fixed = t.alloc()
            t.mem[fixed] = RAM | 1 << 54 | 1 << 10 | 2 << 6 | 3 << 8 | 1 << 2 | 1
            tcr |= tsz | {12: 0, 16: 1, 14: 2}[gran] << 14 | 25 << 16 | 2 << 30
            tcr |= (r.random() < 0.05) << 7
            ttbr0, ttbr1 = s1.root, fixed
        # QEMU gets Device-GRE combined with stage 2 Non-cacheable wrong, and
        # with FWB, a stage 2 Device type weaker than that of stage 1.
        gre = 0x04 if s2 else 0x0c
        mair = [r.choice([0x00, 0x04, gre, 0x44, 0xff, 0xbb, 0x4f, 0xf4]) for _ in range(8)]
        mair[1] = 0xff
        sctlr = 0x30d00800 | 1 << 2 | 1 << 12 | 1 | (r.random() < 0.25) << 19
        sctlr |= (r.random() < 0.15) << 1                       # A: alignment checks
        vtcr = 25 | 1 << 6 | 1 << 8 | 1 << 10 | 3 << 12 | 5 << 16 | 1 << 31
        vha = r.getrandbits(1)
        vtcr |= vha << 21 | (vha & r.getrandbits(1)) << 22
        hcr = 1 << 31 | int(s2) | fwb << 46
        probes = []
        for _ in range(args.probes):
            va = s1.add()
            top = 64 - tsz
            if upper:
                va |= ones(64) & ~ones(top)
            if r.random() < 0.15:
                va ^= r.getrandbits(8) << 56                    # address tag
            elif r.random() < 0.05:
                va ^= 1 << r.randrange(top, 56) if top < 56 else 0
            probes.append(va)
        if only:
            if c != only[0]:
                continue
            probes = probes[only[1]:only[1] + 1]
        out.append(f"    .quad {tcr:#x}, {ttbr0:#x}, {ttbr1:#x}, {sum(m << 8 * i for i, m in enumerate(mair)):#x}")
        out.append(f"    .quad {sctlr:#x}, {vtcr:#x}, {vttbr:#x}, {hcr:#x}")
        dirty = hd or (s2 and vtcr >> 22 & 1)
        out.append(f"    .quad W{c}, P{c}, {int(upper)}, {int(bool(dirty))}")
        out += [f"    .quad {a:#x}, {v:#x}" for a, v in sorted(t.mem.items())]
        out.append(f"W{c}:")
        out += [f"    .quad {va:#x}" for va in probes]
        out.append(f"P{c}:")
        if only:
            print(f"tcr {tcr:#x} sctlr {sctlr:#x} mair {[hex(m) for m in mair]} vtcr {vtcr:#x} "
                  f"stage2 {s2} hcr {hcr:#x} dirty {int(bool(dirty))} upper {upper} granule {gran} va {probes[0]:#x}")
    out.append("configs_end:")
    with open(args.output, "w") as f:
        f.write("\n".join(out) + "\n")


if __name__ == "__main__":
    main()
