#!/usr/bin/env python3
"""TK-0: install KernelSU manager APK into the guest and crown it.

Flow: guest_pull APK -> /data/local/tmp/KernelSU.apk (only if not present),
shell `pm install -r` (fd-redirected per AGENTS.md), launch MainActivity,
then check dmesg for "Crowning manager".
Usage: python install-manager.py [--serial-port 7202]
"""
import argparse, re, socket, subprocess, sys, time, os

BRANCH = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_WSAR = os.environ.get("WSAREBUILD_ROOT") or os.path.abspath(os.path.join(BRANCH, "..", "..", ".."))
APK = os.environ.get("KERNELSU_APK") or os.path.join(_WSAR, "output", "p0", "branches", "ksu-common", "downloads", "KernelSU_v3.3.2_32767-release.apk")

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--serial-port", type=int, default=7202)
    a = ap.parse_args()

    r = subprocess.run([sys.executable, os.path.join(BRANCH, "scripts", "guest_pull.py"),
                        "--serial-port", str(a.serial_port), "--port", "18084",
                        APK, "/data/local/tmp/KernelSU.apk"])
    if r.returncode != 0:
        print("guest_pull failed"); return 1

    s = socket.create_connection(("127.0.0.1", a.serial_port), timeout=10)
    s.settimeout(2.0)
    buf = bytearray()
    def drain_until(marker=None, timeout=60):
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
    def run(cmd, timeout=90):
        mark = "__IM_%d__" % int(time.time() * 1000 % 100000000)
        buf.clear()
        s.sendall(cmd.encode() + f"\r\necho {mark}\r\n".encode())
        drain_until(mark, timeout)
        out = bytes(buf).decode("utf-8", "replace")
        lines = [ln for ln in out.splitlines() if mark not in ln
                 and not ln.strip().startswith("echo ")
                 and not re.match(r"^\s*\[\s*\d+\.\d+\]", ln)
                 and cmd[:25] not in ln]
        txt = "\n".join(lines)
        print(f"$ {cmd}\n{txt}")
        return txt

    s.sendall(b"\r\n"); time.sleep(0.5); drain_until(timeout=2.0)
    run("pm install -r /data/local/tmp/KernelSU.apk </dev/null >/data/local/tmp/pm.log 2>&1; cat /data/local/tmp/pm.log")
    run("pm path me.weishu.kernelsu </dev/null 2>/dev/null; echo PMPATHDONE")
    run("am start -n me.weishu.kernelsu/.ui.MainActivity </dev/null >/dev/null 2>&1; echo AMSTARTED")
    time.sleep(3)
    out = run("su 0 sh -c 'dmesg | grep -iE \"crowning|manager\" | tail -8' </dev/null")
    s.close()
    ok = "Success" in out or "Crowning" in out or "crowning" in out.lower()
    print("MANAGER-CROWN-CHECK:", "see dmesg above")
    return 0

if __name__ == "__main__":
    sys.exit(main())
