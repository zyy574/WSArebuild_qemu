#!/usr/bin/env python3
"""Upload a file to guest over the serial console via base64 streaming.

Usage: python serial_upload.py <local_file> <guest_path> [--port 7202] [--chunk 512]
Guest side: `su 0 base64 -d > <guest_path>` reads b64 from tty stdin until EOT (Ctrl-D).
A drain thread consumes tty output concurrently to avoid socket backpressure stalls.
Verifies sha256 host vs guest.
"""
import argparse, base64, hashlib, socket, sys, threading, time

stop_drain = threading.Event()
rxbuf = bytearray()

def drain_loop(s):
    s.settimeout(0.5)
    while not stop_drain.is_set():
        try:
            c = s.recv(65536)
        except socket.timeout:
            continue
        except OSError:
            return
        if not c:
            return
        rxbuf.extend(c)

def wait_for(s, marker, timeout):
    t0 = time.time()
    while time.time() - t0 < timeout:
        if marker.encode() in bytes(rxbuf):
            return True
        time.sleep(0.2)
    return False

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=7202)
    ap.add_argument("--chunk", type=int, default=512)
    ap.add_argument("--delay", type=float, default=0.015)
    ap.add_argument("local_file")
    ap.add_argument("guest_path")
    a = ap.parse_args()

    data = open(a.local_file, "rb").read()
    sha = hashlib.sha256(data).hexdigest()
    b64 = base64.encodebytes(data)
    print(f"{a.local_file}: {len(data)}B sha256={sha} b64={len(b64)}B", flush=True)

    s = socket.create_connection(("127.0.0.1", a.port), timeout=10)
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    th = threading.Thread(target=drain_loop, args=(s,), daemon=True)
    th.start()
    s.sendall(b"\r\n")
    time.sleep(1.0)

    def cmd(c, wait_marker=None, timeout=20):
        mark = "__UP_%d__" % int(time.time() * 1000 % 100000000)
        s.sendall(c.encode() + f"; echo {mark}\r\n".encode())
        if wait_marker is True:
            wait_for(s, mark, timeout)
        return mark

    # sanity: prompt responsive, kill stale decoders, echo off
    cmd("su 0 sh -c 'pkill -9 base64; pkill -9 nc' </dev/null")
    time.sleep(1.0)
    cmd("stty -echo")
    time.sleep(0.5)
    rxbuf.clear()
    mark = cmd(f"su 0 base64 -d > {a.guest_path}", wait_marker=False)
    time.sleep(1.5)
    t0 = time.time()
    for i in range(0, len(b64), a.chunk):
        s.sendall(b64[i:i + a.chunk])
        if a.delay:
            time.sleep(a.delay)
    print(f"streamed {len(b64)}B in {time.time()-t0:.1f}s, EOT...", flush=True)
    time.sleep(1.0)
    s.sendall(b"\x04")
    time.sleep(1.5)
    s.sendall(b"stty echo\r\n")
    time.sleep(0.5)
    rxbuf.clear()
    cmd(f"ls -l {a.guest_path}; sha256sum {a.guest_path}", wait_marker=True, timeout=30)
    time.sleep(1.0)
    out = bytes(rxbuf).decode("utf-8", "replace")
    stop_drain.set()
    s.close()
    tail = "\n".join(out.splitlines()[-15:])
    print(tail)
    ok = sha in out
    print("SHA MATCH:", ok)
    sys.exit(0 if ok else 1)

if __name__ == "__main__":
    main()
