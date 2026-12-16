#!/usr/bin/env python3
"""Generate a KernelSU v4 /data/adb/ksu/.allowlist granting root to the serial shell.

Format (kernel/policy/allowlist.c + uapi/app_profile.h, x86_64 ABI verified by probe):
  u32 magic 0x7f4b5355 ('\\x7fKSU'), u32 version 4, then struct app_profile[784] entries.
Offsets (sizeof app_profile=784, root_profile=248):
  version@0 key@4 curr_uid@260 allow_su@264 rp.use_default@272 rp.template@273 rp.profile@536
  rp: uid@+0 gid@+4 groups_count@+8 groups@+12 caps@+144 domain@+168 namespaces@+232 flags@+240
Profile values mirror kernel init_default_profiles() + manager default flag
FLAG_KSU_NO_NEW_PRIVS. NOTE: kernel prunes entries whose (key,uid) is absent from
/data/system/packages.list at boot_completed, so --key must match the package name
registered for uid 2000 there (verify on guest; default com.android.shell).

Usage: python gen-allowlist.py <out> [--key com.android.shell] [--uid 2000]
"""
import argparse, struct, sys

SIZE = 784
RP = 536  # offset of rp_config.profile within app_profile

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("out")
    ap.add_argument("--key", default="com.android.shell")
    ap.add_argument("--uid", type=int, default=2000)
    a = ap.parse_args()

    buf = bytearray(SIZE)
    struct.pack_into("<I", buf, 0, 4)                                  # version
    kb = a.key.encode()
    assert len(kb) < 256
    buf[4:4 + len(kb)] = kb                                            # key
    struct.pack_into("<i", buf, 260, a.uid)                            # curr_uid
    buf[264] = 1                                                       # allow_su
    buf[272] = 0                                                       # rp_config.use_default = false
    # template_name @273 left empty
    struct.pack_into("<i", buf, RP + 0, 0)                             # rp.uid = 0
    struct.pack_into("<i", buf, RP + 4, 0)                             # rp.gid = 0
    struct.pack_into("<I", buf, RP + 8, 1)                             # groups_count = 1
    struct.pack_into("<i", buf, RP + 12, 0)                            # groups[0] = 0
    struct.pack_into("<QQQ", buf, RP + 144,                            # capabilities = CAP_FULL_SET
                     0xFFFFFFFFFFFFFFFF, 0xFFFFFFFFFFFFFFFF, 0xFFFFFFFFFFFFFFFF)
    dom = b"u:r:ksu:s0"
    buf[RP + 168:RP + 168 + len(dom)] = dom                            # selinux_domain
    struct.pack_into("<i", buf, RP + 232, 0)                           # namespaces = INHERITED
    struct.pack_into("<Q", buf, RP + 240, 1)                           # flags = FLAG_KSU_NO_NEW_PRIVS

    hdr = struct.pack("<II", 0x7f4b5355, 4)
    open(a.out, "wb").write(hdr + bytes(buf))
    print(f"wrote {a.out}: {len(hdr) + SIZE} bytes, key={a.key} uid={a.uid}")

if __name__ == "__main__":
    main()
