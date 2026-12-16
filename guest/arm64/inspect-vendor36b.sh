#!/bin/bash
set -eu
W=/mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36
cd "$W"
echo "=== uwb xml stat ==="
debugfs -R "stat /etc/permissions/android.hardware.uwb.xml" vendor-part36.img 2>/dev/null | head -8
debugfs -R "ls /etc/permissions" vendor-part36.img 2>/dev/null | tr ' ' '\n' | grep -i uwb || echo "no uwb in permissions listing"
echo "=== guest-wifi-enable.sh ==="
debugfs -R "dump /etc/init/guest-wifi-enable.sh /tmp/gwes.sh" vendor-part36.img 2>/dev/null
cat /tmp/gwes.sh
echo "=== stat guest-wifi ==="
debugfs -R "stat /etc/init/guest-wifi-enable.sh" vendor-part36.img 2>/dev/null | head -8
echo "=== init.ranchu.rc (wifi/boot refs) ==="
debugfs -R "dump /etc/init/hw/init.ranchu.rc /tmp/ranchu.rc" vendor-part36.img 2>/dev/null
grep -n "guest-wifi\|ranchu-net\|on boot\|lock_settings\|mac80211" /tmp/ranchu.rc || true
echo "=== modules.load ==="
debugfs -R "dump /lib/modules/modules.load /tmp/modload.txt" vendor-part36.img 2>/dev/null
cat /tmp/modload.txt
