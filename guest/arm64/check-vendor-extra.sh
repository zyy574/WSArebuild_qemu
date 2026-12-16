#!/bin/bash
W=/mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36
echo "=== /bin ==="
debugfs -R "ls /bin" "$W/vendor-raw36.img" 2>/dev/null | head -30
echo "=== /apex ==="
debugfs -R "ls /apex" "$W/vendor-raw36.img" 2>/dev/null | head -20
echo "=== su paths ==="
for f in /bin/su /xbin/su; do echo "-- $f"; debugfs -R "stat $f" "$W/vendor-raw36.img" 2>/dev/null | head -3; done
echo "=== fstab.ranchu in vendor ==="
debugfs -R "cat /etc/fstab.ranchu" "$W/vendor-raw36.img" 2>/dev/null | head -20
