#!/bin/sh
# Compare g6emu and QEMU on every supported encoding.
# Usage: isa.sh G6EMU [gen_isa.py options]; prints each mismatch by name.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
src=$here/../../src/cpu
emu=$(realpath "$1"); shift
case " $* " in
*" --vl 512 "*) vl="-V 512" cpu=max,sve512=on,sme512=on;;
*" --vl 256 "*) vl="-V 256" cpu=max,sve256=on;;
*) vl="-V 128" cpu=max;;
esac
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
python3 "$here/gen_isa.py" "$src/a64_table.inc" "$src/a64_table.c" "$tmp/t.S" --list "$@" > "$tmp/list"
aarch64-linux-gnu-gcc -nostdlib -static -no-pie -Wl,--build-id=none,--no-warn-rwx-segments \
    -I"$here/../asm" -Wa,-I"$here/../asm" -T "$here/../asm/link.ld" -o "$tmp/t.elf" "$tmp/t.S"
"$emu" $vl -v "$tmp/t.elf" > "$tmp/a" 2> "$tmp/err" </dev/null || { echo "g6emu failed: $?"; tail -3 "$tmp/err"; }
timeout 120 qemu-system-aarch64 -M virt,mte=on -cpu $cpu,pauth-qarma3=on -nographic -semihosting -kernel "$tmp/t.elf" \
    </dev/null 2>&1 | tr -d '\r' > "$tmp/b"
case " $* " in
*" --only "*) diff "$tmp/a" "$tmp/b" && echo same; exit;;
esac
total=$(wc -l < "$tmp/list")
[ "$(wc -l < "$tmp/a")" = "$total" ] || echo "g6emu ran $(wc -l < "$tmp/a") of $total"
[ "$(wc -l < "$tmp/b")" = "$total" ] || echo "qemu ran $(wc -l < "$tmp/b") of $total"
paste -d' ' "$tmp/list" "$tmp/a" "$tmp/b" | awk '$4 != $5' > "$tmp/bad"
if [ -s "$tmp/bad" ]; then
    awk '{print $3}' "$tmp/bad" | sort | uniq -c | sort -rn | head -"${SHOW:-60}"
    head -"${SHOW:-60}" "$tmp/bad" | awk '{print $1, $2, $3}' > "${BAD_LIST:-/dev/null}"
    echo "$(wc -l < "$tmp/bad") of $total differ"
    exit 1
fi
echo "$total instructions match"
