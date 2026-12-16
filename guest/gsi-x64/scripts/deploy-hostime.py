#!/usr/bin/env python3
"""TK-0: deploy hostime IME into the guest WITHOUT relying on image-bundled su.

Flow: guest_pull hostime.apk -> shell `pm install -r` -> `ime enable` + `ime set`
(all pm/cmd fd-redirected per AGENTS.md) -> verify pm path + ime current.
The catalog LIST check happens host-side via p0mgr agent (guest dials 10.0.2.2:17003);
this script verifies install/enable/current only.
Usage: python deploy-hostime.py [--serial-port 7202] [--apk path]
"""
import argparse, os, re, socket, subprocess, sys, time

BRANCH = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_WSAR = os.environ.get("WSAREBUILD_ROOT") or os.path.abspath(os.path.join(BRANCH, "..", "..", ".."))
DEF_APK = os.path.join(_WSAR, "output", "p0", "hostime", "hostime.apk")

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--serial-port", type=int, default=7202)
    ap.add_argument("--apk", default=DEF_APK)
    a = ap.parse_args()

    r = subprocess.run([sys.executable, os.path.join(BRANCH, "scripts", "guest_pull.py"),
                        "--serial-port", str(a.serial_port), "--port", "18083",
                        a.apk, "/data/local/tmp/hostime.apk"])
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
        # Send cmd + echo MARK, wait for MARK, then keep draining until the
        # serial goes quiet (the echoed input line contains MARK too, so
        # MARK alone does not mean the output has arrived yet).
        mark = "__DH_%d__" % int(time.time() * 1000 % 100000000)
        buf.clear()
        s.sendall(cmd.encode() + f"\r\necho {mark}\r\n".encode())
        drain_until(mark, timeout)
        quiet_since = time.time()
        last_len = len(buf)
        drain_deadline = time.time() + 25.0  # TK-2: bound total drain (GSI UWB spam never goes quiet)
        while time.time() - quiet_since < 3.0 and time.time() < drain_deadline:
            try:
                c = s.recv(65536)
            except socket.timeout:
                c = b""
            if c:
                buf.extend(c)
                quiet_since = time.time()
                last_len = len(buf)
            if len(buf) != last_len:
                quiet_since = time.time()
                last_len = len(buf)
        out = bytes(buf).decode("utf-8", "replace")
        lines = [ln for ln in out.splitlines() if mark not in ln
                 and not ln.strip().startswith("echo ")
                 and not re.match(r"^\s*[\d.]+", ln)
                 and cmd[:25] not in ln
                 and "console:/" not in ln]
        txt = "\n".join(lines)
        print(f"$ {cmd}\n{txt}")
        return txt

    s.sendall(b"\r\n"); time.sleep(0.5); drain_until(timeout=2.0)
    run("pm install -r /data/local/tmp/hostime.apk </dev/null >/data/local/tmp/pm.log 2>&1; cat /data/local/tmp/pm.log")
    run("ime enable com.p0.hostime/.P0HostIme </dev/null >/data/local/tmp/ime.log 2>&1; cat /data/local/tmp/ime.log")
    run("ime set com.p0.hostime/.P0HostIme </dev/null >/data/local/tmp/ime.log 2>&1; cat /data/local/tmp/ime.log")
    out = run("settings get secure default_input_method </dev/null >/data/local/tmp/ime.log 2>&1; cat /data/local/tmp/ime.log; echo IMECURDONE")
    run("pm path com.p0.hostime </dev/null >/data/local/tmp/pm.log 2>&1; cat /data/local/tmp/pm.log; echo PMPATHDONE")
    run("am start -n com.p0.hostime/.TestActivity </dev/null >/dev/null 2>&1; echo TESTACTDONE")
    run("su 0 cmd deviceidle whitelist +com.p0.hostime </dev/null 2>&1; echo WLHOSTIME")
    run("su 0 am startservice -n com.p0.hostime/.P0CatalogService </dev/null 2>&1; echo CATSVCDONE")
    s.close()
    ok = "com.p0.hostime/.P0HostIme" in out
    print("HOSTIME-CURRENT:", ok)
    return 0 if ok else 1

if __name__ == "__main__":
    sys.exit(main())
