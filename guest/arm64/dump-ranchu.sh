#!/bin/bash
W=/mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36
debugfs -R "dump /etc/init/hw/init.ranchu.rc $W/init.ranchu.rc.36" "$W/vendor-part36.img" >/dev/null 2>&1
sed -n '75,135p' "$W/init.ranchu.rc.36"
