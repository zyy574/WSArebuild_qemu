#!/bin/bash
# TK-2: patch the branch vendor.img copy for GSI boot:
#  1. /etc/fstab.ranchu -> GSI adaptation (scripts/fstab.ranchu.gsi)
#  2. /etc/init/ksu-gsi.rc -> console + KSU mark-refresh + logcat services
#  3. /build.prop += ro.uwb.supported=0 (harmless marker; not the fix)
#  4. rm /etc/permissions/android.hardware.uwb.xml (ROOT FIX for the UWB serial
#     flood: the GSI carries the com.android.uwb system_server module; this
#     vendor permission xml makes PackageManager report the
#     android.hardware.uwb feature, so UwbService initializes and blocks in
#     ServiceManagerCppClient waiting for ITUwb/default -> servicemanager
#     retries ctl.interface_start forever on the serial console. Removing the
#     feature declaration keeps UwbService disabled; ranchu has no UWB device)
#  5. rm /apex/com.android.hardware.uwb.apex (drop the vendor UWB HAL package
#     too so no HAL service can be started)
#  6. /bin/su hardlink -> toybox_vendor (GSI ships no su; KernelSU execve
#     hook redirects marked-shell execs named "su" to /data/adb/ksud)
# Labels mirror stock: fstab/rc = vendor_configs_file, build.prop = vendor_file.
# Companion to make-gsi-branch.ps1. Idempotent.
# Prereqs: WSL with debugfs/e2fsck (e2fsprogs).
set -eu
REPO=${WSAREBUILD_ROOT:?set WSAREBUILD_ROOT}/output/p0/branches/gsi-ksu
V=$REPO/image/vendor.img
VPART_SIZE=101711872
STAGE=$(mktemp -d)
cleanup() { rm -rf "$STAGE"; }
trap cleanup EXIT

dd if="$V" of="$STAGE/vp.img" bs=1M skip=1 status=none
truncate -s $VPART_SIZE "$STAGE/vp.img"
debugfs -R "dump /build.prop $STAGE/build.prop.orig" "$STAGE/vp.img" 2>/dev/null
cp "$STAGE/build.prop.orig" "$STAGE/build.prop.new"
grep -q "^ro.uwb.supported=" "$STAGE/build.prop.new" || echo "ro.uwb.supported=0" >> "$STAGE/build.prop.new"
{
  echo "rm /apex/com.android.hardware.uwb.apex"
  echo "rm /etc/permissions/android.hardware.uwb.xml"
  echo "rm /etc/init/ksu-gsi.rc"
  echo "rm /bin/ksu-gsi-bootstrap.sh"
  echo "rm /bin/su"
  echo "ln /bin/toybox_vendor /bin/su"
  echo "rm /etc/fstab.ranchu"
  echo "write $REPO/scripts/fstab.ranchu.gsi /etc/fstab.ranchu"
  echo "sif /etc/fstab.ranchu mode 0100644"
  echo "sif /etc/fstab.ranchu uid 0"
  echo "sif /etc/fstab.ranchu gid 0"
  echo "ea_set /etc/fstab.ranchu security.selinux u:object_r:vendor_configs_file:s0"
  echo "write $REPO/scripts/ksu-gsi.rc /etc/init/ksu-gsi.rc"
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
debugfs -w "$STAGE/vp.img" < "$STAGE/debugfs.cmds" > "$STAGE/debugfs.log" 2>&1 || true
grep -iE "error|not found|permission" "$STAGE/debugfs.log" | head -10 || true
e2fsck -fy "$STAGE/vp.img" 2>&1 | tail -2
dd if="$STAGE/vp.img" of="$V" bs=1M seek=1 conv=notrunc status=none
echo "[vendor] patched: $(stat -c%s "$V") bytes"
echo "--- verify ---"
debugfs -R "stat /bin/su" "$STAGE/vp.img" 2>/dev/null | grep -E "Inode|Mode" | head -2
debugfs -R "dump /build.prop $STAGE/build.prop.check" "$STAGE/vp.img" 2>/dev/null
grep -i uwb "$STAGE/build.prop.check"
debugfs -R "cat /etc/init/ksu-gsi.rc" "$STAGE/vp.img" 2>/dev/null | head -6
debugfs -R "ls -p /apex" "$STAGE/vp.img" 2>/dev/null | grep -i uwb && echo "ERROR: uwb apex still present" || echo "uwb apex removed OK"
debugfs -R "ls -p /etc/permissions" "$STAGE/vp.img" 2>/dev/null | grep -i uwb && echo "ERROR: uwb permission xml still present" || echo "uwb permission xml removed OK"
echo VENDOR-PATCH-DONE
