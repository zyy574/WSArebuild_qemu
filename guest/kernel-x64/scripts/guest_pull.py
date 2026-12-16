#!/usr/bin/env python3
"""Pull a file INTO the guest: host TCP listener + guest `nc` connects out to 10.0.2.2.

Usage: python guest_pull.py <local_file> <guest_path> [--port 18080] [--serial-port 7102]
Guest side (via serial): `nc 10.0.2.2 <port> > <guest_path>` (toybox nc, raw TCP, no HTTP).
Host accepts one connection, streams the file, closes. Verifies guest sha256sum.
Requires guest network up (see scripts/wifi-prep.ps1) and slirp guest->host via 10.0.2.2.
"""
import argparse, hashlib, socket, sys, threading, time

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=18080)
    ap.add_argument("--serial-port", type=int, default=7102)
    ap.add_argument("local_file")
    ap.add_argument("guest_path")
    a = ap.parse_args()

    data = open(a.local_file, "rb").read()
    sha = hashlib.sha256(data).hexdigest()
    print(f"local {a.local_file}: {len(data)}B sha256={sha}", flush=True)

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("0.0.0.0", a.port))
    srv.listen(1)
    srv.settimeout(120)

    def serve():
        try:
            conn, addr = srv.accept()
            print(f"guest connected from {addr}", flush=True)
            conn.sendall(data)
            conn.shutdown(socket.SHUT_WR)
            # wait for guest nc to consume everything and close (FIN), avoid RST truncation
            conn.settimeout(30)
            try:
                while conn.recv(65536):
                    pass
            except socket.timeout:
                print("serve: guest drain timeout", flush=True)
            conn.close()
            print("sent + closed", flush=True)
        except Exception as e:
            print("serve err:", e, flush=True)

    th = threading.Thread(target=serve, daemon=True)
    th.start()

    ser = socket.create_connection(("127.0.0.1", a.serial_port), timeout=10)
    ser.settimeout(2.0)
    ser.sendall(b"\r\n")
    time.sleep(0.5)
    try:
        ser.recv(65536)
    except socket.timeout:
        pass
    ser.sendall(f"su 0 rm -f {a.guest_path} </dev/null; nc 10.0.2.2 {a.port} > {a.guest_path}\r\n".encode())
    th.join(timeout=180)
    time.sleep(2.0)

    buf = b""
    ser.sendall(f"ls -l {a.guest_path}; sha256sum {a.guest_path}\r\n".encode())
    t0 = time.time()
    while time.time() - t0 < 15:
        try:
            c = ser.recv(65536)
        except socket.timeout:
            continue
        if not c:
            break
        buf += c
        if b"console:/" in buf and sha.encode() in buf:
            break
    out = buf.decode("utf-8", "replace")
    print("\n".join(out.splitlines()[-10:]))
    ok = sha in out
    print("SHA MATCH:", ok)
    ser.close(); srv.close()
    sys.exit(0 if ok else 1)

if __name__ == "__main__":
    main()
