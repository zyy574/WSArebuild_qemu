#!/bin/bash
W=/mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36
cd "$W"
echo "=== stat /etc/init/guest-wifi-enable.sh ==="
debugfs -R "stat /etc/init/guest-wifi-enable.sh" vendor-part36.img 2>/dev/null | head -16
echo "=== ls -l /etc/init (guest lines) ==="
debugfs -R "ls -l /etc/init" vendor-part36.img 2>/dev/null | grep -i guest || echo "(none)"
echo "=== try cat via dump to file ==="
rm -f /tmp/gwes.sh
debugfs -R "dump /etc/init/guest-wifi-enable.sh /tmp/gwes.sh" vendor-part36.img 2>&1 | head -3
ls -l /tmp/gwes.sh 2>/dev/null && head -40 /tmp/gwes.sh
echo "=== search rc files mentioning guest-wifi ==="
for rc in /etc/init/hw/init.ranchu.rc /etc/init/hw/init.ranchu.wifi.rc; do
  debugfs -R "dump $rc /tmp/x.rc" vendor-part36.img >/dev/null 2>&1 && grep -l "guest" /tmp/x.rc 2>/dev/null || true
done
grep -rn "guest-wifi" /tmp/x.rc 2>/dev/null || echo "(no guest-wifi ref in ranchu.rc)"
echo "=== init.ranchu-core.sh head ==="
debugfs -R "dump /bin/init.ranchu-core.sh /tmp/core.sh" vendor-part36.img >/dev/null 2>&1
grep -n "guest-wifi\|lock_settings" /tmp/core.sh 2>/dev/null || head -30 /tmp/core.sh 2>/dev/null
