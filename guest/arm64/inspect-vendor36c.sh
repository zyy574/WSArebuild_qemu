#!/bin/bash
W=/mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36
cd "$W"
echo "=== stat guest-wifi-enable.sh ==="
debugfs -R "stat /etc/init/guest-wifi-enable.sh" vendor-part36.img 2>/dev/null | head -12
echo "=== cat guest-wifi-enable.sh ==="
debugfs -R "cat /etc/init/guest-wifi-enable.sh" vendor-part36.img 2>/dev/null
echo "=== init.ranchu.rc refs ==="
debugfs -R "cat /etc/init/hw/init.ranchu.rc" vendor-part36.img 2>/dev/null > /tmp/ranchu.rc
grep -n "guest-wifi\|ranchu-net\|on boot\|lock_settings\|mac80211\|service " /tmp/ranchu.rc | head -30
echo "=== modules.load ==="
debugfs -R "cat /lib/modules/modules.load" vendor-part36.img 2>/dev/null
echo "=== uwb xml content ==="
debugfs -R "cat /etc/permissions/android.hardware.uwb.xml" vendor-part36.img 2>/dev/null | head -20
