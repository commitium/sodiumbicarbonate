#!/bin/sh
# Boot Linux to a shell on all cores, run commands there and check the results.
# Usage: linux.sh G6EMU DIR PROGRAMS [PIXEL_DIR]
# DIR is as written by tools/build-linux.sh. PROGRAMS is where the built Linux
# programs of tests/guest are. PIXEL_DIR is as written by tools/get-pixel-kernel.sh;
# its kernel is used if given, at EL2 so that guest/kvm.c can run a virtual machine.
emu=$1 dir=$2 programs=$3 pixel=${4:-}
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
cp "$programs/regs" "$programs/mte_user" "$programs/sme_user" "$programs/perf_user" "$programs/kvm" "$tmp/root/"
(cd "$tmp/root" && find . | cpio -o -H newc -R 0:0 --quiet | gzip) | cat "$dir/initramfs.gz" - > "$tmp/initramfs"
sed "s,/tmp/,$tmp/tmp/,g" "$tmp/work" > "$tmp/host"
LC_ALL=C sh "$tmp/host" > "$tmp/expected" 2>/dev/null

{
    echo "stty -echo; PS1=; echo; echo BEGIN"
    cat "$tmp/work"
    cat <<'EXTRA'
echo END
/regs
/mte_user
echo "cores $(nproc)"
echo "C1-Ultra $(grep -c 'CPU part.*0xd8c' /proc/cpuinfo), C1-Pro $(grep -c 'CPU part.*0xd8b' /proc/cpuinfo)"
a=$(cut -d. -f1 /proc/uptime); sleep 3; b=$(cut -d. -f1 /proc/uptime); echo "slept $((b - a))"
EXTRA
    if [ "$pixel" ]; then
        # It has much hardware that is not there to complain about.
        echo "dmesg | grep -E 'BUG:|Oops|stall|unhandled|Internal error' | sed 's/^/PROBLEM: /'"
        echo "dmesg | grep -o 'Protected nVHE mode initialized successfully'"
        echo /kvm
        echo /sme_user            # Linux 6.12 has SME disabled
        echo /perf_user           # and our configuration of it has no perf
        echo 'echo "board $(tr -d "\0" < /proc/device-tree/compatible)"'
    else
        echo "dmesg | grep -iE 'warn|bug|oops|error|stall|unhandled' | sed 's/^/PROBLEM: /'"
    fi
    echo "poweroff -f"
} > "$tmp/input"
if [ "$pixel" ]; then
    # At EL2, like the phone, where Android's hypervisor stays behind.
    set -- -e 2 -k "$pixel/Image" -d "$pixel/malibu-b0.dtb"
else
    set -- -k "$dir/Image" -c console=ttyAMA0
fi
"$emu" "$@" -i "$tmp/initramfs" -n 200000000000 \
    < "$tmp/input" 2>&1 | tr -d '\r' > "$tmp/log"
sed -n '/^BEGIN$/,/^END$/p' "$tmp/log" | sed '1d;$d' > "$tmp/actual"

ok=true
check() { grep -qE "$1" "$tmp/log" || { echo "missing: $1"; ok=false; }; }
[ -s "$tmp/expected" ] && diff "$tmp/expected" "$tmp/actual" || ok=false
check '^cores 7$'
check '^C1-Ultra 1, C1-Pro 6$'
check '^registers fine$'
check '^memory tagging works$'
check '^slept [34]$'
check 'reboot: Power down'
[ -z "$pixel" ] || { check '^board google,mbu$'; check '^Protected nVHE'
                    check '^virtual machine: <SwT0>$'; check '^matrix extension works$'
                    check '^performance counters work$'; }
if grep '^PROBLEM' "$tmp/log"; then ok=false; fi
$ok || { tail -40 "$tmp/log"; exit 1; }
echo "Linux booted, worked and powered off"
