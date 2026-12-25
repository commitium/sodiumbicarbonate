#!/usr/bin/env python3
"""Translated and interpreted code must agree on all registers at any moment.

Usage: translated.py G6EMU PROGRAM.elf...
Runs are deterministic, so when they differ this finds the first tick where they do.
"""
import subprocess
import sys


def state(emulator, program, ticks, *options):
    done = subprocess.run([emulator, "-r", "-n", str(ticks), *options, program], stdin=subprocess.DEVNULL,
                          capture_output=True, timeout=100)
    return done.stderr.decode()


def main():
    emulator, *programs = sys.argv[1:]
    for program in programs:
        good = 0
        for ticks in [997 * i for i in range(1, 30)]:
            if state(emulator, program, ticks) == state(emulator, program, ticks, "-I"):
                good = ticks
                continue
            while ticks - good > 1:
                middle = (good + ticks) // 2
                if state(emulator, program, middle) == state(emulator, program, middle, "-I"):
                    good = middle
                else:
                    ticks = middle
            sys.exit(f"{program}: different after tick {ticks}. Before it:\n{state(emulator, program, good, '-I')}\n"
                     f"translated:\n{state(emulator, program, ticks)}\ninterpreted:\n{state(emulator, program, ticks, '-I')}")
    print("translated code agrees")


if __name__ == "__main__":
    main()
