#!/usr/bin/env python3
"""Push a file into the guest via guest-side `nc -l` over slirp hostfwd.

Usage: python guest_push.py <hostfwd_port> <local_file> <guest_path> [--serial-port 7202]
Steps: serial -> `nc -l -p 5555 > <guest_path>` ; tcp connect hostfwd -> stream file ;
serial -> verify with ls -l + sha256sum (host computes sha256 too).
"""
import argparse, hashlib, socket, sys, time

def serial_connect(port):
    s = socket.create_connection(("127.0.0.1", port), timeout=10)
    s.settimeout(2.0)
    s.sendall(b"\r\n")
    time.sleep(0.5)
    try:
        s.recv(65536)
    except socket.timeout:
        pass
    return s

def drain(s, seconds):
    buf = b""
    t0 = time.time()
    while time.time() - t0 < seconds:
        try:
            c = s.recv(65536)
        except socket.timeout:
            continue
        if not c:
            break
        buf += c
    return buf

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--serial-port", type=int, default=7202)
    ap.add_argument("hostfwd_port", type=int)
    ap.add_argument("local_file")
    ap.add_argument("guest_path")
    a = ap.parse_args()

    data = open(a.local_file, "rb").read()
    want_sha = hashlib.sha256(data).hexdigest()
    print(f"local {a.local_file}: {len(data)} bytes sha256={want_sha}")

    ser = serial_connect(a.serial_port)
    ser.sendall(f"nc -l -p 5555 > {a.guest_path}\r\n".encode())
    time.sleep(2.0)
    drain(ser, 1.0)

    t0 = time.time()
    tcp = socket.create_connection(("127.0.0.1", a.hostfwd_port), timeout=15)
    tcp.sendall(data)
    tcp.shutdown(socket.SHUT_WR)
    print(f"sent {len(data)} bytes in {time.time()-t0:.1f}s, waiting guest nc EOF...")
    time.sleep(2.0)
    tcp.close()

    out = drain(ser, 10).decode("utf-8", "replace")
    print("serial after transfer:", out[-500:])
    ser.sendall(f"ls -l {a.guest_path}; sha256sum {a.guest_path}\r\n".encode())
    time.sleep(2.0)
    out = drain(ser, 8).decode("utf-8", "replace")
    print(out[-800:])
    ok = want_sha in out
    print("SHA MATCH:", ok)
    ser.close()
    sys.exit(0 if ok else 1)

if __name__ == "__main__":
    main()
