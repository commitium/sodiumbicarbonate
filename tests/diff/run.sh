#!/bin/sh
# Usage: run.sh G6EMU QEMU ELF [LEVEL [CORES]] -- output and exit status must match
# exactly. LEVEL is the exception level to start at: 1 (default), 2 or 3.
emu=$1 qemu=$2 elf=$3 level=${4:-1} cores=${5:-1} machine=virt,gic-version=3,mte=on
[ "$level" -ge 2 ] && machine=$machine,virtualization=on
[ "$level" -ge 3 ] && machine=$machine,secure=on
a=$(timeout 60 "$emu" -e "$level" -s "$cores" -n 1000000000 "$elf") ; sa=$?
b=$(timeout 60 "$qemu" -M "$machine" -cpu max,pauth-qarma3=on -smp "$cores" -nographic -semihosting -kernel "$elf" </dev/null); sb=$?
b=$(printf '%s' "$b" | tr -d '\r')
if [ "$sa" != "$sb" ] || [ "$a" != "$b" ]; then
    echo "MISMATCH: g6emu status $sa, qemu status $sb"
    printf '%s\n' "$a" > "$elf.g6emu.txt"
    printf '%s\n' "$b" > "$elf.qemu.txt"
    diff "$elf.g6emu.txt" "$elf.qemu.txt" | head -10
    exit 1
fi
[ "$sa" = 0 ] && [ -n "$a" ]
