#!/usr/bin/env python3
"""The virtual phone's devices under Linux: display, touchscreen, keyboard and serial ports.

Usage: devices.py G6EMU LINUX_DIR [OPTIONS...]
Linux draws a picture, which must arrive at a VNC viewer and in the file for it. The viewer
then touches the screen and presses keys, which Linux must notice.
"""
import os
import re
import select
import socket
import struct
import subprocess
import sys
import tempfile
import time

W, H = 200, 120


class Guest:
    def __init__(self, command):
        self.process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT)
        self.text = b""

    def expect(self, pattern, seconds=120):
        """Wait for a pattern after what was last found."""
        end = time.monotonic() + seconds
        while not (m := re.search(pattern, self.text)):
            if not select.select([self.process.stdout], [], [], max(0, end - time.monotonic()))[0]:
                sys.exit(f"timeout: {pattern}\n{self.text.decode(errors='replace')[-3000:]}")
            data = os.read(self.process.stdout.fileno(), 65536)
            if not data:
                sys.exit(f"ended: {pattern}\n{self.text.decode(errors='replace')[-3000:]}")
            self.text += data.replace(b"\r", b"")
        self.text = self.text[m.end():]
        return m

    def run(self, command):
        self.process.stdin.write(command.encode() + b"\n")
        self.process.stdin.flush()

    def ask(self, command):
        self.run(command + "; echo DONE")
        text = self.expect(rb"(?s)(.*?)DONE\n")[1].decode()
        # The shell also says when jobs in the background are done.
        return re.sub(r"(?m)^\[\d+\].*\n", "", text).strip()


class Viewer:
    def __init__(self, port):
        self.s = socket.create_connection(("127.0.0.1", port), 60)
        assert self.read(12) == b"RFB 003.008\n"
        self.s.sendall(b"RFB 003.008\n")
        assert self.read(2) == b"\1\1"
        self.s.sendall(b"\1")
        assert self.read(4) == bytes(4)
        self.s.sendall(b"\1")
        w, h, *_, name = struct.unpack(">HH16sI", self.read(24))
        self.read(name)
        assert (w, h) == (W, H)
        self.s.sendall(struct.pack(">BxH2i", 2, 2, 0, -223))

    def read(self, n):
        data = b""
        while len(data) < n:
            part = self.s.recv(n - len(data))
            assert part, "the connection ended"
            data += part
        return data

    def picture(self, changes_only=False, bits=32):
        self.s.sendall(struct.pack(">BBHHHH", 3, changes_only, 0, 0, W, H))
        kind, count, x, y, w, h, encoding = struct.unpack(">BxHHHHHi", self.read(16))
        assert (kind, count, x, y, w, h, encoding) == (0, 1, 0, 0, W, H, 0)
        return self.read(W * H * bits // 8)

    def mouse(self, buttons, x, y):
        self.s.sendall(struct.pack(">BBHH", 5, buttons, x, y))

    def key(self, symbol, down):
        self.s.sendall(struct.pack(">BBxxI", 4, down, symbol))


def main():
    emulator, linux, *options = sys.argv[1:]
    with socket.create_server(("127.0.0.1", 0)) as s:
        port = s.getsockname()[1]
    with tempfile.TemporaryDirectory() as tmp:
        g = Guest([emulator, *options, "-k", f"{linux}/Image", "-i", f"{linux}/initramfs.gz",
                   "-c", "console=ttyAMA0", "-g", f"{W}x{H}", "-w", str(port),
                   "-p", f"{tmp}/screen", "-l", f"{tmp}/log"])
        try:
            check(g, port, tmp)
        finally:
            g.process.kill()
            g.process.wait()
    print("display, input and serial ports work")


def check(g, port, tmp):
    g.expect(rb"Tensor G6 emulator: .*\n")
    g.run("stty -echo; PS1=; echo READY")
    g.expect(rb"\nREADY\n")

    # The display: lines of different colours, made from a few that the shell can write.
    assert g.ask("cat /sys/class/graphics/fb0/virtual_size") == f"{W},{H}"
    stride = int(g.ask("cat /sys/class/graphics/fb0/stride"))
    assert stride == W * 4
    v = Viewer(port)
    g.ask("echo 0,0 > /sys/class/graphics/fb0/pan")     # switches the screen on
    g.ask("many() { i=0; while [ $i -lt $1 ]; do printf \"$2\"; i=$((i + 1)); done; }")
    g.ask(r"(many 50 '\063\042\021\000'; many 50 '\377\000\000\000'; many 100 '\000\377\000\000') > /tmp/line")
    g.ask(f"i=0; while [ $i -lt {H} ]; do cat /tmp/line; i=$((i + 1)); done > /tmp/p; cat /tmp/p > /dev/fb0; sleep 1")
    colours = [0x112233] * 50 + [0x0000ff] * 50 + [0x00ff00] * 100
    expected = struct.pack(f"<{W}I", *colours) * H
    assert v.picture() == expected, "wrong picture"
    # Only when something changes is there another.
    g.run("sleep 1; printf '\\001\\002\\003\\000' > /dev/fb0; echo DONE")
    changed = v.picture(changes_only=True)
    assert changed == struct.pack("<I", 0x030201) + expected[4:], "wrong change"
    g.expect(rb"DONE\n")
    # 16 bits per pixel, big-endian.
    v.s.sendall(struct.pack(">B3x4B3H3B3x", 0, 16, 16, 1, 1, 31, 63, 31, 11, 5, 0))
    assert v.picture(bits=16)[2:2 * W] == struct.pack(
        f">{W - 1}H", *[(c >> 16) * 31 // 255 << 11 | (c >> 8 & 255) * 63 // 255 << 5 | (c & 255) * 31 // 255
                        for c in colours[1:]]), "wrong 16-bit picture"
    g.ask("sleep 2")
    with open(f"{tmp}/screen", "rb") as f:
        header, pixels = f.read(15), f.read()
    assert header == b"P6\n%d %d\n255\n" % (W, H)
    assert pixels == bytes([3, 2, 1]) + b"".join(c.to_bytes(3, "big") for c in (colours * H)[1:]), "wrong file"

    # Input: what evdev reports, without the time and the ends of the reports.
    def events(name, count, action):
        g.ask(f"d=$(basename $(dirname $(dirname $(grep -l '{name}' /sys/class/input/event*/device/name))));"
              f"(dd if=/dev/input/$d bs=24 count={count} 2>/dev/null | od -An -v -tx1 -w24 > /tmp/events) & sleep 1")
        action()
        text = g.ask("wait; cat /tmp/events")
        found = [struct.unpack("<HHi", bytes.fromhex(l)[16:]) for l in text.splitlines()]
        return [e for e in found if e[0]]

    def touch():
        v.mouse(0, 1, 1)                # nothing
        v.mouse(1, 30, 40)
        v.mouse(1, 199, 119)
        v.mouse(0, 199, 119)

    found = events("Emulated touchscreen", 14, touch)
    assert found == [(3, 0x39, 0), (3, 0x35, 30), (3, 0x36, 40), (3, 0, 30), (3, 1, 40), (1, 0x14a, 1),
                     (3, 0x35, 199), (3, 0x36, 119), (3, 0, 199), (3, 1, 119),
                     (3, 0x39, -1), (1, 0x14a, 0)][:len(found)] and len(found) >= 11, found

    keys = [(ord("q"), 16), (ord("M"), 50), (ord("*"), 9), (ord("/"), 53), (0xff1b, 158), (0xff0d, 28), (ord("\\"), 43)]

    def press():
        for symbol, _ in keys:
            v.key(symbol, 1)
            v.key(symbol, 0)

    found = events("Emulated keyboard", 4 * len(keys), press)
    assert found == [(1, code, down) for _, code in keys for down in (1, 0)], found

    # Serial ports.
    assert g.ask("ls /sys/class/virtio-ports | wc -l") == "20"
    # They forget their settings when nobody has them open.
    g.ask("exec 3<>/dev/hvc2; stty raw <&3; echo 'a line for the log' >&3; echo nothing > /dev/hvc7; sleep 1")
    with open(f"{tmp}/log") as f:
        assert f.read() == "a line for the log\n"
    answer = g.ask("exec 3<>/dev/hvc18; stty raw -echo <&3;"
                   r"printf '\000\000\000\000\014\000\000\000list-sensors' >&3; dd bs=1 count=12 <&3 2>/dev/null | od -An -tx1")
    assert bytes.fromhex(answer) == struct.pack("<II", 2 | 1 << 31, 4) + b"503\n", answer
    problems = g.ask("dmesg | grep -iE 'warn|bug|oops|error|stall|unhandled'")
    assert not problems, problems
    g.run("poweroff -f")
    g.expect(rb"Power down")
    assert g.process.wait(30) == 0


if __name__ == "__main__":
    main()
