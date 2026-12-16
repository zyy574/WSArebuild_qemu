#!/usr/bin/env python3
"""Minimal guest serial-shell driver for TK-0 branch tests.

Connects to the QEMU isa-serial TCP socket (branch default 127.0.0.1:7102),
runs one command, waits for an end marker, prints output. Usage:
  python serial_exec.py [--port 7102] [--timeout 30] "cmd..."
Repeated --cmd allowed. Each cmd is echoed back with rc marker.
"""
import argparse, re, socket, sys, time

KLOG_RE = re.compile(r"^\[\s*\d+\.\d+\]")

def recv_until(sock, marker, timeout):
    sock.settimeout(2.0)
    buf = b""
    end = time.time() + timeout
    while time.time() < end:
        try:
            chunk = sock.recv(65536)
        except socket.timeout:
            continue
        except OSError:
            break
        if not chunk:
            break
        buf += chunk
        if marker.encode() in buf:
            break
    return buf.decode("utf-8", "replace")

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=7102)
    ap.add_argument("--timeout", type=float, default=30.0)
    ap.add_argument("--wait-ready", type=float, default=0.0,
                    help="seconds to poll getprop sys.boot_completed first")
    ap.add_argument("cmds", nargs="+")
    a = ap.parse_args()

    s = socket.create_connection(("127.0.0.1", a.port), timeout=10)
    s.sendall(b"\r\n")
    time.sleep(0.5)
    recv_until(s, "\x00NEVER", 1.0)  # drain banner

    def run(cmd, timeout):
        marker = "__TK0_END_%d__" % int(time.time()*1000 % 100000000)
        # marker echo: print marker + rc on its own line
        full = cmd + "; echo " + marker + " rc=$?\r\n"
        s.sendall(full.encode())
        out = recv_until(s, marker, timeout)
        # strip the echoed command line and marker tail
        lines = out.splitlines()
        keep = []
        for ln in lines:
            if ln.strip().startswith(cmd[:40]):
                continue
            if KLOG_RE.match(ln.strip()):
                continue
            keep.append(ln)
        txt = "\n".join(keep)
        # cut at marker
        idx = txt.find(marker)
        if idx >= 0:
            txt = txt[:idx]
        return txt.strip()

    if a.wait_ready > 0:
        t0 = time.time()
        while time.time() - t0 < a.wait_ready:
            out = run("getprop sys.boot_completed", 10)
            if any(ln.strip() == "1" for ln in out.splitlines()):
                print(f"[boot_completed after {time.time()-t0:.1f}s]")
                break
            time.sleep(3)
        else:
            print("[boot_completed NOT reached]", file=sys.stderr)

    for cmd in a.cmds:
        t0 = time.time()
        out = run(cmd, a.timeout)
        print(f"$ {cmd}")
        print(out)
        print(f"[rc-marker seen in {time.time()-t0:.1f}s]")
    s.close()

if __name__ == "__main__":
    main()
