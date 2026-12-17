#!/usr/bin/env python3
"""Patch libndk_translation.so to tolerate non-canonical host x86_64 sa_restorer.

Android 16 (API 36) libndk_translation.so has ConvertHostSigactionToGuest() at
0x3430e0.  After calling host sigaction(), it validates the old host
sa_restorer bytes against the canonical x86_64 sigreturn stub
(48 c7 c0 0f 00 00 00 0f 05) and calls __android_log_assert() if another host
library installed a custom restorer.  The guest copy has SA_RESTORER stripped
and its restorer cleared anyway, so we skip the fatal branch with two NOPs at
file offset 0x3430f8 (jne 0x34314a -> nop; nop).

Usage: patch-ndk-restorer.py /path/to/staging/system/lib64/libndk_translation.so
"""
import hashlib
import sys

ORIGINAL_SHA256 = "fbadc774c989534a567e6af8fd16d2c00727b1f1d9cc778bf538d6b59ed9776d"
PATCHED_SHA256 = "843f789d9890ab653bdaf08c6cd122b69fb113d3557140c8a3e03a259e0f14ae"
PATCH_OFFSET = 0x3430F8
ORIGINAL_BYTES = b"\x75\x50"
PATCHED_BYTES = b"\x90\x90"


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    path = sys.argv[1]
    data = bytearray(open(path, "rb").read())
    digest = hashlib.sha256(data).hexdigest()
    if digest == PATCHED_SHA256:
        print(f"already patched: {path}")
        return 0
    if digest != ORIGINAL_SHA256:
        print(
            f"unexpected libndk_translation.so SHA-256 {digest}; expected "
            f"{ORIGINAL_SHA256} (upstream x86_64-36_r07) or {PATCHED_SHA256}",
            file=sys.stderr,
        )
        return 1
    if data[PATCH_OFFSET:PATCH_OFFSET + 2] != ORIGINAL_BYTES:
        print(
            f"unexpected bytes at {PATCH_OFFSET:#x}: "
            f"{bytes(data[PATCH_OFFSET:PATCH_OFFSET + 2]).hex()}, "
            f"expected {ORIGINAL_BYTES.hex()}",
            file=sys.stderr,
        )
        return 1
    data[PATCH_OFFSET:PATCH_OFFSET + 2] = PATCHED_BYTES
    with open(path, "wb") as f:
        f.write(data)
    new_digest = hashlib.sha256(data).hexdigest()
    assert new_digest == PATCHED_SHA256, new_digest
    print(f"patched: {path} sha256={new_digest}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())