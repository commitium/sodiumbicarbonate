#!/bin/sh
# Boot Linux to a shell on all cores, run commands there and check the results.
# Usage: linux.sh G6EMU DIR REGS
# DIR is as written by tools/build-linux.sh, REGS is the program guest/regs.S.
emu=$1 dir=$2 regs=$3
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT

# Work whose output must equal the host's.
cat > "$tmp/work" <<'WORK'
seq 1 3000 | sha256sum
(for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14; do seq $i 4000 | md5sum > /tmp/r$i & done; wait); cat /tmp/r1 /tmp/r7 /tmp/r14
awk 'BEGIN { for (i = 1; i < 500; i++) s += sin(i) / sqrt(i); printf "%.9f %.6e\n", s, exp(s) }'
i=0; while [ $i -lt 60 ]; do i=$((i + $(echo 1))); done; echo $i forks
seq 1 20000 | gzip -c | gunzip -c | sort -n -r | head -n 2 | tr '\n' ' '; echo
WORK
mkdir "$tmp/tmp" "$tmp/root"
# The kernel accepts several archives in a row.
cp "$regs" "$tmp/root/regs"
(cd "$tmp/root" && find . | cpio -o -H newc -R 0:0 --quiet | gzip) | cat "$dir/initramfs.gz" - > "$tmp/initramfs"
sed "s,/tmp/,$tmp/tmp/,g" "$tmp/work" > "$tmp/host"
LC_ALL=C sh "$tmp/host" > "$tmp/expected" 2>/dev/null

{
    echo "stty -echo; PS1=; echo; echo BEGIN"
    cat "$tmp/work"
    cat <<'EXTRA'
echo END
/regs
echo "cores $(nproc)"
echo "C1-Ultra $(grep -c 'CPU part.*0xd8c' /proc/cpuinfo), C1-Pro $(grep -c 'CPU part.*0xd8b' /proc/cpuinfo)"
a=$(cut -d. -f1 /proc/uptime); sleep 3; b=$(cut -d. -f1 /proc/uptime); echo "slept $((b - a))"
dmesg | grep -iE 'warn|bug|oops|error|stall|unhandled' | sed 's/^/PROBLEM: /'
poweroff -f
EXTRA
} > "$tmp/input"
"$emu" -k "$dir/Image" -i "$tmp/initramfs" -c "console=ttyAMA0" -n 200000000000 \
    < "$tmp/input" 2>&1 | tr -d '\r' > "$tmp/log"
sed -n '/^BEGIN$/,/^END$/p' "$tmp/log" | sed '1d;$d' > "$tmp/actual"

ok=true
check() { grep -qE "$1" "$tmp/log" || { echo "missing: $1"; ok=false; }; }
[ -s "$tmp/expected" ] && diff "$tmp/expected" "$tmp/actual" || ok=false
check '^cores 7$'
check '^C1-Ultra 1, C1-Pro 6$'
check '^registers fine$'
check '^slept [34]$'
check 'reboot: Power down'
if grep '^PROBLEM' "$tmp/log"; then ok=false; fi
$ok || { tail -40 "$tmp/log"; exit 1; }
echo "Linux booted, worked and powered off"
