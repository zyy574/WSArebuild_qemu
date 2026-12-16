#!/bin/bash
# R158 follow-up: fresh GSI userdata (6GiB ext4) seeded with ksud-aarch64 + allowlist
# (adapted from x64 TK-2 make-gsi-userdata.sh; ksud from ksu-common downloads).
set -eu
W=/mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36
KSU=/mnt/f/WorkBuddy/WSArebuild/output/p0/branches/ksu-common
GSIK=/mnt/f/WorkBuddy/WSArebuild/output/p0/branches/gsi-ksu
UD=$W/userdata-gsi36.raw
SZ=6442450944
command -v fuse2fs >/dev/null || { echo "ERROR fuse2fs missing" >&2; exit 1; }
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
cp "$KSU/downloads/ksud-aarch64-linux-android" "$MNT/adb/ksud"
chmod 755 "$MNT/adb/ksud"
cp "$GSIK/.allowlist" "$MNT/adb/ksu/.allowlist"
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
echo "[userdata-gsi36] created: $UD ($(stat -c%s "$UD") bytes)"
debugfs -R "stat /adb/ksud" "$UD" 2>/dev/null | grep -q "Mode:" || { echo "ERROR: /adb/ksud missing" >&2; exit 1; }
debugfs -R "stat /adb/ksu/.allowlist" "$UD" 2>/dev/null | grep -q "Mode:" || { echo "ERROR: .allowlist missing" >&2; exit 1; }
echo USERDATA-GSI36-DONE
