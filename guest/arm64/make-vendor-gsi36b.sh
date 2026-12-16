#!/bin/bash
# Round 2 console fix on vendor-gsi36.img:
#  - vendor_file_contexts += /dev/ttyAMA0 console_device (GSI plat lacks ttyAMA rule;
#    init was denied opening console -> no serial shell at all)
#  - vendor ueventd.rc += /dev/ttyAMA0 0660 system system
#  - p0-keyguard service: run script directly (shebang), not /vendor/bin/sh binary
#    (init->vendor_shell_exec transition undefined in GSI policy; ranchu-setup pattern works)
set -eu
W=/mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36
STAGE=$(mktemp -d)
trap 'rm -rf "$STAGE"' EXIT
V=$W/vendor-gsi36.img
debugfs -R "dump /etc/selinux/vendor_file_contexts $STAGE/vfc" "$V" >/dev/null 2>&1
grep -q "ttyAMA0" "$STAGE/vfc" || echo "/dev/ttyAMA0                    u:object_r:console_device:s0" >> "$STAGE/vfc"
debugfs -R "dump /etc/ueventd.rc $STAGE/vu.rc" "$V" >/dev/null 2>&1
grep -q "ttyAMA0" "$STAGE/vu.rc" || echo "/dev/ttyAMA0          0660    system  system" >> "$STAGE/vu.rc"
debugfs -R "dump /etc/init/hw/init.ranchu.rc $STAGE/ranchu.rc" "$V" >/dev/null 2>&1
python3 - "$STAGE/ranchu.rc" <<'PYEOF'
import sys
p = sys.argv[1]
s = open(p).read()
old = "service p0-keyguard /vendor/bin/sh /etc/init/p0-keyguard.sh"
new = "service p0-keyguard /etc/init/p0-keyguard.sh"
assert old in s, "p0-keyguard service line not found"
s = s.replace(old, new)
open(p, "w").write(s)
print("[vendor-gsi36b] ranchu.rc p0-keyguard command fixed")
PYEOF
{
  echo "rm /etc/selinux/vendor_file_contexts"
  echo "write $STAGE/vfc /etc/selinux/vendor_file_contexts"
  echo "sif /etc/selinux/vendor_file_contexts mode 0100644"
  echo "sif /etc/selinux/vendor_file_contexts uid 0"
  echo "sif /etc/selinux/vendor_file_contexts gid 0"
  echo "ea_set /etc/selinux/vendor_file_contexts security.selinux u:object_r:vendor_configs_file:s0"
  echo "rm /etc/ueventd.rc"
  echo "write $STAGE/vu.rc /etc/ueventd.rc"
  echo "sif /etc/ueventd.rc mode 0100644"
  echo "sif /etc/ueventd.rc uid 0"
  echo "sif /etc/ueventd.rc gid 0"
  echo "ea_set /etc/ueventd.rc security.selinux u:object_r:vendor_configs_file:s0"
  echo "rm /etc/init/hw/init.ranchu.rc"
  echo "write $STAGE/ranchu.rc /etc/init/hw/init.ranchu.rc"
  echo "sif /etc/init/hw/init.ranchu.rc mode 0100644"
  echo "sif /etc/init/hw/init.ranchu.rc uid 0"
  echo "sif /etc/init/hw/init.ranchu.rc gid 0"
  echo "ea_set /etc/init/hw/init.ranchu.rc security.selinux u:object_r:vendor_file:s0"
} > "$STAGE/debugfs.cmds"
debugfs -w "$V" < "$STAGE/debugfs.cmds" > "$STAGE/debugfs.log" 2>&1 || true
grep -iE "error|not found|permission" "$STAGE/debugfs.log" | head -10 || true
e2fsck -fy "$V" 2>&1 | tail -2
echo "[vendor-gsi36b] verify:"
debugfs -R "cat /etc/selinux/vendor_file_contexts" "$V" 2>/dev/null | grep ttyAMA || echo "ERROR ttyAMA rule missing"
debugfs -R "cat /etc/ueventd.rc" "$V" 2>/dev/null | grep ttyAMA || echo "ERROR ueventd rule missing"
debugfs -R "cat /etc/init/hw/init.ranchu.rc" "$V" 2>/dev/null | grep -A2 "service p0-keyguard" | head -4
ls -l "$V"
echo VENDOR-GSI36B-DONE
