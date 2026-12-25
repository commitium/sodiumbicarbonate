#!/bin/sh
# Compare address translation in g6emu and QEMU on random tables.
# Usage: mmu.sh G6EMU [gen_mmu.py options]
set -eu
here=$(cd "$(dirname "$0")" && pwd)
emu=$(realpath "$1"); shift
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
python3 "$here/gen_mmu.py" "$tmp/t.S" "$@" | tee "$tmp/config"
aarch64-linux-gnu-gcc -nostdlib -static -no-pie -Wl,--build-id=none,--no-warn-rwx-segments \
    -I"$here/../asm" -Wa,-I"$here/../asm" -T "$here/../asm/link.ld" -o "$tmp/t.elf" "$tmp/t.S"
"$emu" -e 2 "$tmp/t.elf" > "$tmp/a" 2> "$tmp/err" </dev/null || { echo "g6emu failed: $?"; tail -3 "$tmp/err"; }
timeout 100 qemu-system-aarch64 -M virt,virtualization=on -m 512 -cpu max,pauth-qarma3=on -nographic -semihosting \
    -kernel "$tmp/t.elf" </dev/null 2>&1 | tr -d '\r' > "$tmp/b"
case " $* " in
*" --only "*)
    # Names for the recorded values, in order.
    { for op in s1e1r s1e0r s1e1rp s12e1r s12e0r; do echo "$op"; done
      grep -q "dirty 1" "$tmp/config" || for op in s1e1w s1e0w s1e1wp s12e1w s12e0w; do echo "$op"; done
      grep -q "upper True" "$tmp/config" ||
      for op in ldr ldr-pan ldtr ldrsb unaligned cross jump-el1 jump-el0 sttr str-pan \
                strw-post str ldadd strh jump-el0-again; do
          for v in x2 esr2 far2 hpfar esr1 far1 spsr1; do echo "$op.$v"; done
      done; echo checksum; echo tables; } > "$tmp/names"
    # Whatever follows is changed descriptors: address, old value, new value.
    n=$(($(wc -l < "$tmp/names") + 1))
    for f in a b; do tail -n +$n "$tmp/$f" | paste -d' ' - - - > "$tmp/$f.pte"; head -n $((n - 1)) "$tmp/$f" > "$tmp/$f.val"; done
    mv "$tmp/a.val" "$tmp/a"; mv "$tmp/b.val" "$tmp/b"
    diff "$tmp/a.pte" "$tmp/b.pte" || true
    paste -d' ' "$tmp/names" "$tmp/a" "$tmp/b" | awk '$2 != $3' | head -"${SHOW:-40}"
    exit;;
esac
n=$(wc -l < "$tmp/b")
[ "$(wc -l < "$tmp/a")" = "$n" ] && [ "$n" -gt 10 ] || { echo "g6emu printed $(wc -l < "$tmp/a") lines, QEMU $n"; exit 1; }
per=$(echo " $* " | sed -n 's/.* --probes \([0-9]*\) .*/\1/p'); per=$((${per:-30} + 1))
paste -d' ' "$tmp/a" "$tmp/b" | awk -v per=$per '$1 != $2 {
    c = int((NR - 1) / per); p = (NR - 1) % per
    print (p == per - 1) ? "config " c " tables" : "--only " c ":" p; bad++ }
    END { print bad + 0 " of " NR " differ"; exit bad != 0 }' | tail -"${SHOW:-15}" > "$tmp/r"
cat "$tmp/r"; tail -1 "$tmp/r" | grep -q '^0 '
