#!/bin/bash
W=/mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36
for f in /etc/selinux/vendor_file_contexts /etc/ueventd.rc /etc/init/hw/init.ranchu.rc; do
  echo "=== $f ==="
  debugfs -R "ea_list $f" "$W/vendor-gsi36.img" 2>/dev/null | head -5
  debugfs -R "stat $f" "$W/vendor-gsi36.img" 2>/dev/null | grep -E "Mode|User" | head -2
done
