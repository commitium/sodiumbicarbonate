#!/usr/bin/env python3
"""Write a random bare-metal test program for the M1 instruction set.

The program runs blocks of random instructions on random register values and
prints a digest of the machine state after each block. Its output under g6emu
must equal its output under QEMU.
"""
import argparse
import random

# x9-x13 are used by puthex, x26 holds the digest, x27/x28 the scratch buffer.
REGS = [*range(0, 9), *range(14, 26), 29]
CONDS = "eq ne cs cc mi pl vs vc hi ls ge lt gt le al".split()
BUF = 512


class Gen:
    def __init__(self, seed):
        self.r = random.Random(seed)

    def reg(self, w, zr=True):
        if zr and self.r.random() < 0.05:
            return w + "zr"
        return f"{w}{self.r.choice(REGS)}"

    def value(self):
        r = self.r
        return r.choice([0, 1, 2**64 - 1, 2**63, 2**63 - 1, 2**31, 2**32 - 1,
                         r.getrandbits(8), r.getrandbits(32), r.getrandbits(64),
                         r.getrandbits(64), r.getrandbits(64)])

    def logical_imm(self, width):
        esize = self.r.choice([e for e in (2, 4, 8, 16, 32, 64) if e <= width])
        ones = self.r.randrange(1, esize)
        rot = self.r.randrange(esize)
        elem = (1 << ones) - 1
        elem = ((elem >> rot) | (elem << (esize - rot))) & ((1 << esize) - 1)
        return sum(elem << i for i in range(0, width, esize))

    def data_insn(self):
        r = self.r
        w = r.choice("wx")
        n = 64 if w == "x" else 32
        d, a, b, c = (self.reg(w) for _ in range(4))
        cond = r.choice(CONDS)
        kind = r.randrange(17)
        if kind == 0:
            op = r.choice(["add", "adds", "sub", "subs"])
            shift = r.choice(["", ", lsl #12"])
            d = self.reg(w, op.endswith("s"))   # otherwise 31 means sp
            return f"{op} {d}, {self.reg(w, False)}, #{r.randrange(4096)}{shift}"
        if kind == 1:
            op = r.choice(["and", "orr", "eor", "ands"])
            d = self.reg(w, op == "ands")
            return f"{op} {d}, {a}, #{self.logical_imm(n):#x}"
        if kind == 2:
            op = r.choice(["movz", "movn", "movk"])
            return f"{op} {d}, #{r.getrandbits(16)}, lsl #{r.randrange(n // 16) * 16}"
        if kind == 3:
            op = r.choice(["sbfm", "bfm", "ubfm"])
            return f"{op} {d}, {a}, #{r.randrange(n)}, #{r.randrange(n)}"
        if kind == 4:
            return f"extr {d}, {a}, {b}, #{r.randrange(n)}"
        if kind == 5:
            op = r.choice(["and", "orr", "eor", "ands", "bic", "orn", "eon", "bics"])
            sh = r.choice(["lsl", "lsr", "asr", "ror"])
            return f"{op} {d}, {a}, {b}, {sh} #{r.randrange(n)}"
        if kind == 6:
            op = r.choice(["add", "adds", "sub", "subs"])
            sh = r.choice(["lsl", "lsr", "asr"])
            return f"{op} {d}, {a}, {b}, {sh} #{r.randrange(n)}"
        if kind == 7:
            op = r.choice(["add", "adds", "sub", "subs"])
            ext = r.choice("uxtb uxth uxtw uxtx sxtb sxth sxtw sxtx".split())
            m = self.reg("x" if w == "x" and ext.endswith("x") else "w")
            d = self.reg(w, op.endswith("s"))
            return f"{op} {d}, {self.reg(w, False)}, {m}, {ext} #{r.randrange(5)}"
        if kind == 8:
            return f"{r.choice(['adc', 'adcs', 'sbc', 'sbcs'])} {d}, {a}, {b}"
        if kind == 9:
            op = r.choice(["ccmp", "ccmn"])
            src = b if r.random() < 0.5 else f"#{r.randrange(32)}"
            return f"{op} {a}, {src}, #{r.randrange(16)}, {cond}"
        if kind == 10:
            return f"{r.choice(['csel', 'csinc', 'csinv', 'csneg'])} {d}, {a}, {b}, {cond}"
        if kind == 11:
            op = r.choice(["udiv", "sdiv", "lslv", "lsrv", "asrv", "rorv"])
            return f"{op} {d}, {a}, {b}"
        if kind == 12:
            sz = r.choice("bhwx")
            op = r.choice(["crc32", "crc32c"]) + sz
            data = self.reg("x" if sz == "x" else "w")
            return f"{op} {self.reg('w')}, {self.reg('w')}, {data}"
        if kind == 13:
            ops = ["rbit", "rev16", "rev", "clz", "cls"] + (["rev32"] if w == "x" else [])
            return f"{r.choice(ops)} {d}, {a}"
        if kind == 14:
            return f"{r.choice(['madd', 'msub'])} {d}, {a}, {b}, {c}"
        if kind == 15:
            op = r.choice(["smaddl", "smsubl", "umaddl", "umsubl"])
            return (f"{op} {self.reg('x')}, {self.reg('w')}, "
                    f"{self.reg('w')}, {self.reg('x')}")
        return f"{r.choice(['smulh', 'umulh'])} {self.reg('x')}, {self.reg('x')}, {self.reg('x')}"

    def mem_insn(self):
        """A load or store that stays inside the scratch buffer (x27 = base)."""
        r = self.r
        log = r.randrange(4)
        size = 1 << log
        sfx = {0: "b", 1: "h", 2: "", 3: ""}[log]
        w = "x" if log == 3 else "w"
        ops = [("ldr" + sfx, w), ("str" + sfx, w)]
        if log < 2:
            ops += [("ldrs" + sfx, "w"), ("ldrs" + sfx, "x")]
        if log == 2:
            ops += [("ldrsw", "x")]
        op, rw = r.choice(ops)
        rt = self.reg(rw)
        slot = r.randrange(BUF // 2 // size, BUF // size - 2) * size
        mode = r.randrange(6)
        setup = f"add x28, x27, #{BUF // 2}"
        imm = r.randrange(-256 // size, 255 // size) * size
        if mode == 0:
            return [f"{op} {rt}, [x27, #{slot}]"]
        if mode == 1:       # unscaled
            unscaled = op.replace("ldr", "ldur").replace("str", "stur")
            return [setup, f"{unscaled} {rt}, [x28, #{imm}]"]
        if mode == 2:
            return [setup, f"{op} {rt}, [x28, #{imm}]!", self.observe()]
        if mode == 3:
            return [setup, f"{op} {rt}, [x28], #{imm}", self.observe()]
        if mode == 4:       # register offset
            ext = r.choice(["lsl", "uxtw", "sxtw", "sxtx"])
            amount = r.choice([0, log])
            index = r.randrange(-8, 8)
            if ext == "uxtw":
                index = abs(index)
            if amount == 0:
                index *= size
            ir = "w" if ext.endswith("w") else "x"
            return [setup, f"mov x8, #{index}",
                    f"{op} {rt}, [x28, {ir}8, {ext} #{amount}]"]
        kind = r.choice(["ldp", "stp", "ldpsw", "ldar", "stlr"])
        if kind in ("ldar", "stlr"):
            reg = self.reg("x" if log == 3 else "w")
            return [f"add x28, x27, #{slot}", f"{kind}{sfx} {reg}, [x28]"]
        pw = "x" if kind == "ldpsw" else r.choice("wx")
        psize = 8 if pw == "x" and kind != "ldpsw" else 4
        a, b = r.sample(REGS, 2)
        off = r.randrange(-16, 15) * psize
        addr = r.choice([f"[x28, #{off}]", f"[x28, #{off}]!", f"[x28], #{off}"])
        return [setup, f"{kind} {pw}{a}, {pw}{b}, {addr}", self.observe()]

    def observe(self):
        """Fold the written-back base (relative to the buffer) into the digest."""
        return "sub x28, x28, x27\n    eor x26, x28, x26, ror #7"

    def branch(self, label):
        r = self.r
        kind = r.randrange(3)
        if kind == 0:
            head = f"b.{r.choice(CONDS)} {label}"
        elif kind == 1:
            head = f"{r.choice(['cbz', 'cbnz'])} {self.reg(r.choice('wx'))}, {label}"
        else:
            w = r.choice("wx")
            bit = r.randrange(32 if w == "w" else 64)
            head = f"{r.choice(['tbz', 'tbnz'])} {self.reg(w)}, #{bit}, {label}"
        return [head, f"add x26, x26, #{r.randrange(1, 4096)}", f"{label}:"]

    def program(self, blocks, length):
        out = ['    .include "common.inc"', "main:", "    mov x19, x30",
               "    str x19, [sp, #-16]!", "    ldr x27, =buf", "    mov x26, #0"]
        for block in range(blocks):
            for reg in REGS:
                out.append(f"    ldr x{reg}, ={self.value():#x}")
            out.append(f"    cmp x{REGS[0]}, x{REGS[1]}")
            for i in range(length):
                roll = self.r.random()
                if roll < 0.70:
                    lines = [self.data_insn()]
                elif roll < 0.93:
                    lines = self.mem_insn()
                else:
                    lines = self.branch(f"L{block}_{i}")
                out += [f"    {line}" for line in lines]
            # Digest all registers and NZCV, then print it.
            for name, cond in (("n", "mi"), ("z", "eq"), ("c", "cs"), ("v", "vs")):
                out += [f"    cset x28, {cond}    // {name}",
                        "    eor x26, x28, x26, ror #63"]
            for reg in REGS:
                out.append(f"    eor x26, x{reg}, x26, ror #7")
            out += ["    mov x0, x26", "    bl puthex",
                    f"    b N{block}", "    .ltorg", f"N{block}:"]
        out += ["    // digest of the scratch buffer"]
        for off in range(0, BUF, 8):
            out += [f"    ldr x0, [x27, #{off}]", "    eor x26, x0, x26, ror #7"]
        out += ["    mov x0, x26", "    bl puthex", "    ldr x30, [sp], #16",
                "    mov x0, #0", "    ret", "    .ltorg", "    .bss",
                "    .balign 16", f"buf: .space {BUF}"]
        return "\n".join(out) + "\n"


def main():
    p = argparse.ArgumentParser()
    p.add_argument("seed", type=int)
    p.add_argument("output")
    p.add_argument("--blocks", type=int, default=200)
    p.add_argument("--length", type=int, default=40)
    args = p.parse_args()
    with open(args.output, "w") as f:
        f.write(Gen(args.seed).program(args.blocks, args.length))


if __name__ == "__main__":
    main()
