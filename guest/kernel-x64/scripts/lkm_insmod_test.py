#!/usr/bin/env python3
"""TK-0 evidence: try loading the official KernelSU LKM on the stock ranchu kernel.
Runs plain insmod and forced insmod, captures stderr + kernel log lines.
"""
import socket, sys, time

PORT = 7102

def main():
    s = socket.create_connection(("127.0.0.1", PORT), timeout=10)
    s.settimeout(2.0)
    buf = bytearray()

    def drain_until(marker=None, timeout=30):
        t0 = time.time()
        while time.time() - t0 < timeout:
            try:
                c = s.recv(65536)
            except socket.timeout:
                c = b""
            if c:
                buf.extend(c)
            if marker and marker.encode() in bytes(buf):
                return True
        return False

    def run(cmd, timeout=30):
        mark = "__LKM_%d__" % int(time.time() * 1000 % 100000000)
        buf.clear()
        s.sendall(b"\r\n")
        time.sleep(0.4)
        drain_until(timeout=1.0)
        buf.clear()
        s.sendall(cmd.encode() + f"\r\necho {mark} rc=$?\r\n".encode())
        ok = drain_until(mark, timeout)
        out = bytes(buf).decode("utf-8", "replace")
        lines = [ln for ln in out.splitlines()
                 if not ln.strip().startswith(cmd[:30]) and mark not in ln
                 and not ln.strip().startswith("echo ")]
        print(f"$ {cmd}")
        print("\n".join(lines))
        print(f"[marker ok={ok}]")
        return out

    s.sendall(b"\r\n")
    time.sleep(0.5)
    drain_until(timeout=2.0)

    run("su 0 sh -c 'insmod /data/local/tmp/kernelsu.ko 2>&1; echo PLAIN_RC=$?' </dev/null")
    run("su 0 sh -c 'dmesg | grep -iE \"kernelsu|version magic|unknown symbol|module\" | tail -20' </dev/null")
    run("su 0 sh -c 'insmod -f /data/local/tmp/kernelsu.ko 2>&1; echo FORCE_RC=$?' </dev/null")
    run("su 0 sh -c 'dmesg | grep -iE \"kernelsu|version magic|unknown symbol|module\" | tail -20' </dev/null")
    run("su 0 sh -c 'lsmod | head -5; grep -i kernelsu /proc/modules; echo LSEND' </dev/null")
    s.close()

if __name__ == "__main__":
    main()
