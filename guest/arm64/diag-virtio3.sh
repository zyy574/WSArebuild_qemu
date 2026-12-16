#!/bin/bash
KT=~/tk0build-arm64/kernel-common
OUT=/mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36/virtio-diag3.txt
{
echo "=== module/main.c protected check ==="
sed -n '1340,1385p' "$KT/kernel/module/main.c"
echo "=== drivers/virtio/Makefile ==="
cat "$KT/drivers/virtio/Makefile"
echo "=== who defines vp_modern_config_vector ==="
grep -rn "vp_modern_config_vector" "$KT/drivers/virtio/" --include="*.c" --include="*.h" | head -10
echo "=== nm vmlinux exact ==="
nm "$KT/vmlinux" 2>/dev/null | grep "vp_modern_config_vector" | head -5
echo "=== nm ko exports ==="
nm /mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36/modules-out-arm64/virtio_pci_modern_dev.ko 2>/dev/null | grep vp_modern | head -5
} > "$OUT" 2>&1
cat "$OUT"
