#!/bin/bash
W=/mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36
echo "=== vendor file_contexts ttyAMA/console ==="
debugfs -R "dump /etc/selinux/vendor_file_contexts /tmp/vfc" "$W/vendor-raw36.img" >/dev/null 2>&1
grep -E "ttyAMA|console" /tmp/vfc | head -10 || echo "(none in vendor_file_contexts)"
echo "=== vendor ueventd.rc tty ==="
debugfs -R "dump /etc/ueventd.rc /tmp/vu.rc" "$W/vendor-raw36.img" >/dev/null 2>&1
grep -E "tty" /tmp/vu.rc | head -10 || echo "(none in vendor ueventd)"
echo "=== GSI system plat_file_contexts ==="
debugfs -R "dump /etc/selinux/plat_file_contexts /tmp/pfc" "$W/gsi64/system.img" >/dev/null 2>&1
grep -E "ttyAMA|/dev/console|ttyS" /tmp/pfc | head -10 || echo "(none in plat)"
echo "=== GSI system ueventd.rc ==="
debugfs -R "dump /etc/ueventd.rc /tmp/gsi-uev.rc" "$W/gsi64/system.img" >/dev/null 2>&1
grep -E "tty" /tmp/gsi-uev.rc | head -15 || echo "(no ueventd.rc in GSI system)"
ls -l /tmp/vfc /tmp/pfc /tmp/vu.rc /tmp/gsi-uev.rc 2>/dev/null
echo "=== ranchu-setup start result in stock boot serial (validator adapt) ==="
grep -n "ranchu-setup" /mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36/serial-gsi-validate.txt 2>/dev/null | head -3 || true
grep -a "ranchu-setup" "$W/../arm64port36/serial-gsi-validate.txt" 2>/dev/null | head -3 || true
