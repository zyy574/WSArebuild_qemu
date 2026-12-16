#!/usr/bin/env python3
"""TK-0 public self-check (host side, drives guest over serial 7102).

Verifies, with PASS/FAIL per item:
  1. kernel carries KernelSU (ksud debug version via supercall == 32767)
  2. feature su_compat enabled (`ksud feature get su_compat` Value: 1)
  3. shell su provenance is KernelSU: `su 0 id` context is u:r:ksu:s0 (AOSP su would be
     u:r:su:s0), `su -V` prints KSU version code 32767, dmesg shows sucompat redirect
  4. ro.debuggable / build type untouched by KSU (expected value via --expect-debuggable)
  5. manager package installed (optional, --expect-manager)

All guest commands redirect output to a file in the guest and the host reads
the file back (serial echo overlap makes direct capture unreliable).

Usage: python ksu-selfcheck.py [--port 7102] [--expect-debuggable 1] [--expect-manager]
Exit code 0 iff all checked items PASS.
Prereq: shell marked (ksud debug mark refresh once after boot) for item 3.
"""
import argparse, socket, sys, time

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=7102)
    ap.add_argument("--expect-debuggable", default=None)
    ap.add_argument("--expect-manager", action="store_true")
    a = ap.parse_args()

    s = socket.create_connection(("127.0.0.1", a.port), timeout=10)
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

    def run(cmd, timeout=40):
        """Run cmd in guest, capture via file, return file content.

        Serial echo interleaving occasionally corrupts the marker lines;
        retry the command when the markers are not cleanly found.
        """
        for _attempt in range(3):
            mark = "__CHK_%d__" % int(time.time() * 1000 % 100000000)
            buf.clear()
            wrap = f"{{ {cmd}; }} >/data/local/tmp/chk.out 2>&1; echo {mark}; cat /data/local/tmp/chk.out; echo {mark}END"
            s.sendall(wrap.encode() + b"\r\n")
            drain_until(mark + "END", timeout)
            out = bytes(buf).decode("utf-8", "replace")
            # extract between lines that are exactly the markers (the echoed
            # command line also contains the marker text, mid-line)
            body_lines = out.splitlines()
            start = next((i for i, ln in enumerate(body_lines) if ln.strip() == mark), None)
            end = next((i for i, ln in enumerate(body_lines) if ln.strip() == mark + "END"), None)
            if start is not None and end is not None and end > start:
                body = "\n".join(body_lines[start + 1:end])
                lines = [ln for ln in body.splitlines()
                         if "console:/" not in ln and "__CHK_" not in ln]
                return "\n".join(lines).strip()
            time.sleep(0.5)  # markers corrupted/missed: retry
        return ""

    s.sendall(b"\r\n")
    time.sleep(0.5)
    drain_until(timeout=2.0)

    results = []
    def check(name, ok, detail=""):
        results.append((name, ok))
        print(f"[{'PASS' if ok else 'FAIL'}] {name} {detail[:100]}", flush=True)

    out = run("su 0 /data/adb/ksud debug version")
    check("kernel KSU version 32767 (supercall)", "32767" in out, out)

    out = run("su 0 /data/adb/ksud feature get su_compat")
    check("feature su_compat on", "Value: 1" in out, out.splitlines()[-1:] and out.splitlines()[-1] or "")

    out = run("su 0 id")
    check("su provenance = KSU domain", "u:r:ksu:s0" in out, out)
    outv = run("su -V")
    check("su -V is KSU (32767)", "32767" in outv, outv)
    run("su 0 true")  # generate fresh sucompat lines in dmesg
    # NOTE: grep patterns containing "->" break under the serial shell
    # (">" is redirection); match on a dmesg tail instead. The su invocation
    # itself emits the redirect lines right before dmesg runs.
    dmesg2 = run("su 0 sh -c 'dmesg | tail -30' </dev/null")
    check("sucompat redirect in dmesg", ("su->ksud" in dmesg2) or ("su found" in dmesg2), dmesg2.splitlines()[-1] if dmesg2 else "")

    if a.expect_debuggable is not None:
        out = run("getprop ro.debuggable")
        vals = [ln.strip() for ln in out.splitlines() if ln.strip()]
        check(f"ro.debuggable == {a.expect_debuggable}", a.expect_debuggable in vals, out)

    if a.expect_manager:
        out = run("pm path me.weishu.kernelsu </dev/null")
        check("manager installed", "package:" in out, out)

    s.close()
    passed = sum(1 for _, ok in results if ok)
    print(f"SELFCHECK {passed}/{len(results)} PASS")
    sys.exit(0 if passed == len(results) else 1)

if __name__ == "__main__":
    main()
