#!/bin/bash
set -eu
W=/mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36
cd "$W"
dd if=img36/vendor.img of=vendor-part36.img bs=1M skip=1 status=none
truncate -s 101711872 vendor-part36.img
ls -l vendor-part36.img
echo "=== uwb xml ==="
debugfs -R "stat /etc/permissions/android.hardware.uwb.xml" vendor-part36.img 2>/dev/null | head -5 || echo "not found"
echo "=== permissions dir ==="
debugfs -R "ls /etc/permissions" vendor-part36.img 2>/dev/null | head -40
echo "=== lib/modules ==="
debugfs -R "ls /lib/modules" vendor-part36.img 2>/dev/null | head -60
echo "=== init scripts ==="
debugfs -R "ls /etc/init" vendor-part36.img 2>/dev/null | head -40
debugfs -R "ls /etc/init/hw" vendor-part36.img 2>/dev/null | head -20
echo "=== guest wifi scripts ==="
for f in /etc/init/guest-wifi-enable.sh /etc/guest-wifi-enable.sh /bin/guest-wifi-enable.sh; do
  debugfs -R "stat $f" vendor-part36.img >/dev/null 2>&1 && echo "FOUND $f" || true
done
debugfs -R "ls /etc" vendor-part36.img 2>/dev/null | head -40
