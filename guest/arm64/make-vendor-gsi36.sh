#!/bin/bash
# R158 follow-up: vendor-gsi36.img from vendor-raw36.img (whole-disk) + GSI patches
# (adapted from x64 TK-2 patch-gsi-vendor.sh): fstab GSI vdX, ksu-gsi.rc,
# ro.uwb.supported=0, rm uwb apex (xml already deleted in raw base), /bin/su hardlink.
set -eu
W=/mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36
STAGE=$(mktemp -d)
cleanup() { rm -rf "$STAGE"; }
trap cleanup EXIT
cp "$W/vendor-raw36.img" "$W/vendor-gsi36.img"
V=$W/vendor-gsi36.img
debugfs -R "stat /bin/toybox_vendor" "$V" 2>/dev/null | grep -q "Mode:" || { echo "ERROR: /bin/toybox_vendor missing" >&2; exit 1; }
debugfs -R "dump /build.prop $STAGE/build.prop.orig" "$V" 2>/dev/null
cp "$STAGE/build.prop.orig" "$STAGE/build.prop.new"
grep -q "^ro.uwb.supported=" "$STAGE/build.prop.new" || echo "ro.uwb.supported=0" >> "$STAGE/build.prop.new"
{
  echo "rm /apex/com.android.hardware.uwb.apex"
  echo "rm /etc/permissions/android.hardware.uwb.xml"
  echo "rm /bin/su"
  echo "ln /bin/toybox_vendor /bin/su"
  echo "rm /etc/fstab.ranchu"
  echo "write $W/fstab.ranchu.gsi36 /etc/fstab.ranchu"
  echo "sif /etc/fstab.ranchu mode 0100644"
  echo "sif /etc/fstab.ranchu uid 0"
  echo "sif /etc/fstab.ranchu gid 0"
  echo "ea_set /etc/fstab.ranchu security.selinux u:object_r:vendor_configs_file:s0"
  echo "rm /etc/init/ksu-gsi.rc"
  echo "write $W/ksu-gsi36.rc /etc/init/ksu-gsi.rc"
  echo "sif /etc/init/ksu-gsi.rc mode 0100644"
  echo "sif /etc/init/ksu-gsi.rc uid 0"
  echo "sif /etc/init/ksu-gsi.rc gid 0"
  echo "ea_set /etc/init/ksu-gsi.rc security.selinux u:object_r:vendor_configs_file:s0"
  echo "rm /build.prop"
  echo "write $STAGE/build.prop.new /build.prop"
  echo "sif /build.prop mode 0100644"
  echo "sif /build.prop uid 0"
  echo "sif /build.prop gid 0"
  echo "ea_set /build.prop security.selinux u:object_r:vendor_file:s0"
} > "$STAGE/debugfs.cmds"
debugfs -w "$V" < "$STAGE/debugfs.cmds" > "$STAGE/debugfs.log" 2>&1 || true
grep -iE "error|not found|permission" "$STAGE/debugfs.log" | head -10 || true
e2fsck -fy "$V" 2>&1 | tail -2
echo "[vendor-gsi36] verify:"
debugfs -R "stat /bin/su" "$V" 2>/dev/null | grep -E "Inode|Mode" | head -2
debugfs -R "dump /build.prop $STAGE/build.prop.check" "$V" 2>/dev/null
grep -i uwb "$STAGE/build.prop.check" || true
debugfs -R "cat /etc/init/ksu-gsi.rc" "$V" 2>/dev/null | head -6
debugfs -R "ls -p /apex" "$V" 2>/dev/null | grep -i uwb && echo "ERROR uwb apex present" || echo "uwb apex removed OK"
debugfs -R "ls -p /etc/permissions" "$V" 2>/dev/null | grep -i uwb && echo "ERROR uwb xml present" || echo "uwb xml removed OK"
debugfs -R "cat /etc/fstab.ranchu" "$V" 2>/dev/null | head -8
ls -l "$V"
echo VENDOR-GSI36-DONE
