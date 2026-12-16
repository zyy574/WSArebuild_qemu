#!/bin/bash
# TK-2: create a fresh, preformatted ext4 userdata seeded with KernelSU
# userspace (/data/adb/ksud + /data/adb/ksu/.allowlist), because:
#  - vendor fstab /data has no formattable flag => an all-zero userdata never
#    gets formatted by vold (must preformat plain ext4; vold then encrypts
#    in place using the encryptionkey partition), and
#  - the GSI user build has no bundled su to bootstrap ksud with, so ksud
#    must be present before first boot; the vendor init service
#    (ksu-gsi-bootstrap.sh) then loads the allowlist + marks the shell.
# Labels/modes mirror the TK-0 guest (ls -laZ /data/adb):
#   /data              0771 system:system system_data_root_file
#   /data/adb,/ksu,*   0700 root:root     adb_data_file
#   /data/adb/ksud     0755 root:root     ksu_file
#   .allowlist         0644 root:root     adb_data_file
# Prereqs: WSL with mke2fs, fuse2fs, debugfs, e2fsck.
set -eu
REPO=${WSAREBUILD_ROOT:?set WSAREBUILD_ROOT}/output/p0/branches/gsi-ksu
KSU=${WSAREBUILD_ROOT:?set WSAREBUILD_ROOT}/output/p0/branches/ksu-common
UD=$REPO/run/s1/ud-gsi.raw
SZ=6442450944
MNT=$(mktemp -d)
cleanup() {
  fusermount3 -u "$MNT" 2>/dev/null || fusermount -u "$MNT" 2>/dev/null || true
  rm -rf "$MNT"
}
trap cleanup EXIT

rm -f "$UD"
truncate -s $SZ "$UD"
mke2fs -t ext4 -F -b 4096 -L userdata "$UD" >/dev/null 2>&1
fuse2fs "$UD" "$MNT" -o fakeroot
[ -d "$MNT" ] || { echo "ERROR: fuse2fs mount failed" >&2; exit 1; }
mkdir -p "$MNT/adb/ksu/bin" "$MNT/adb/ksu/lib" "$MNT/adb/ksu/log"
[ -x "$MNT/adb/ksu/bin" ] || { echo "ERROR: mountpoint not writable/populated" >&2; exit 1; }
cp "$KSU/downloads/ksud-x86_64-linux-android" "$MNT/adb/ksud"
chmod 755 "$MNT/adb/ksud"
cp "$REPO/.allowlist" "$MNT/adb/ksu/.allowlist"
chmod 644 "$MNT/adb/ksu/.allowlist"
ln -sf /data/adb/ksud "$MNT/adb/ksu/bin/su"
ln -sf /data/adb/ksud "$MNT/adb/ksu/bin/ksud"
ln -sf /data/adb/ksud "$MNT/adb/ksu/bin/resetprop"
ln -sf /data/adb/ksud "$MNT/adb/ksu/bin/busybox"
chmod 700 "$MNT/adb" "$MNT/adb/ksu" "$MNT/adb/ksu/bin" "$MNT/adb/ksu/lib" "$MNT/adb/ksu/log"
fusermount3 -u "$MNT" 2>/dev/null || fusermount -u "$MNT" 2>/dev/null || true

{
  echo "sif / mode 040771"
  echo "sif / uid 1000"
  echo "sif / gid 1000"
  echo "ea_set / security.selinux u:object_r:system_data_root_file:s0"
  for d in /adb /adb/ksu /adb/ksu/bin /adb/ksu/lib /adb/ksu/log; do
    echo "sif $d mode 040700"
    echo "sif $d uid 0"
    echo "sif $d gid 0"
    echo "ea_set $d security.selinux u:object_r:adb_data_file:s0"
  done
  echo "sif /adb/ksud mode 0100755"
  echo "sif /adb/ksud uid 0"
  echo "sif /adb/ksud gid 0"
  echo "ea_set /adb/ksud security.selinux u:object_r:ksu_file:s0"
  echo "sif /adb/ksu/.allowlist mode 0100644"
  echo "sif /adb/ksu/.allowlist uid 0"
  echo "sif /adb/ksu/.allowlist gid 0"
  echo "ea_set /adb/ksu/.allowlist security.selinux u:object_r:adb_data_file:s0"
} > "$MNT.debugfs.cmds"
debugfs -w "$UD" < "$MNT.debugfs.cmds" > "$MNT.debugfs.log" 2>&1 || true
grep -iE "error|not found|permission" "$MNT.debugfs.log" | head -10 || true
rm -f "$MNT.debugfs.cmds" "$MNT.debugfs.log"
e2fsck -fy "$UD" 2>&1 | tail -2
echo "[userdata] created: $UD ($(stat -c%s "$UD") bytes)"
debugfs -R "ls -l /adb" "$UD" 2>/dev/null | head -6
debugfs -R "ls -l /adb/ksu" "$UD" 2>/dev/null | head -8
# Hard assert: seeded ksud + allowlist must be inside the image.
debugfs -R "stat /adb/ksud" "$UD" 2>/dev/null | grep -q "Mode:" || { echo "ERROR: /adb/ksud missing in userdata image" >&2; exit 1; }
debugfs -R "stat /adb/ksu/.allowlist" "$UD" 2>/dev/null | grep -q "Mode:" || { echo "ERROR: .allowlist missing in userdata image" >&2; exit 1; }
debugfs -R "dump /adb/ksu/.allowlist $MNT.allow.check" "$UD" 2>/dev/null || true
cmp "$MNT.allow.check" "$REPO/.allowlist" || { echo "ERROR: seeded .allowlist content mismatch" >&2; exit 1; }
rm -f "$MNT.allow.check"
echo USERDATA-DONE
