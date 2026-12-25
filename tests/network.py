#!/usr/bin/env python3
"""The network card under Linux: an address by DHCP, and data in both directions.

Usage: network.py G6EMU LINUX_DIR [OPTIONS...]
Runs in a network namespace of its own, so nothing here touches the real network.
"""
import hashlib
import os
import socket
import subprocess
import sys
import threading

SIZE = 4 << 20
HOST = "192.0.2.1"
PORT = 8000


def serve(listener, data, received):
    """Two connections: send the data on the first, and receive it on the second."""
    c, _ = listener.accept()
    with c:
        c.sendall(data)
    c, _ = listener.accept()
    with c:
        while part := c.recv(65536):
            received.append(part)


def main():
    if "INSIDE" not in os.environ:
        os.environ["INSIDE"] = "1"
        os.execvp("unshare", ["unshare", "--user", "--map-current-user", "--keep-caps", "--net", sys.executable, *sys.argv])
    emulator, linux, *options = sys.argv[1:]
    for command in ("link set lo up", "link add net0 type dummy", f"addr add {HOST}/24 dev net0",
                    "link set net0 up", "route add default via 192.0.2.254"):
        subprocess.run(["ip", *command.split()], check=True)
    data, received = os.urandom(SIZE), []
    listener = socket.create_server((HOST, PORT))
    threading.Thread(target=serve, args=(listener, data, received), daemon=True).start()
    script = f"""stty -echo; PS1=
ip link set eth0 up
udhcpc -i eth0 -n -q 2>&1 | grep obtained
ip -4 addr show eth0 | grep -o 'inet [0-9.]*'
nc {HOST} {PORT} < /dev/null > /tmp/data; md5sum < /tmp/data
nc -w 5 {HOST} {PORT} < /tmp/data; echo sent
dmesg | grep -iE 'warn|bug|oops|error|stall|unhandled' | sed 's/^/PROBLEM: /'
poweroff -f
"""
    done = subprocess.run([emulator, *options, "-N", "-k", f"{linux}/Image", "-i", f"{linux}/initramfs.gz",
                           "-c", "console=ttyAMA0"], input=script.encode(), stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, timeout=100)
    text = done.stdout.decode(errors="replace").replace("\r", "")
    digest = hashlib.md5(data).hexdigest()
    ok = ("inet 10.0.2.15" in text and digest in text and "\nPROBLEM" not in text and
          b"".join(received) == data and done.returncode == 0)
    if not ok:
        sys.exit(f"{text[-3000:]}\nexpected {digest}, received {sum(map(len, received))} bytes, status {done.returncode}")
    print("network works")


if __name__ == "__main__":
    main()
