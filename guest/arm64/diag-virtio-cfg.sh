#!/bin/bash
KT=~/tk0build-arm64/kernel-common
OUT=/mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36/virtio-cfg.txt
{
echo "=== our .config ==="
grep -E "^CONFIG_VIRTIO_PCI|^CONFIG_VIRTIO_PCI_MODERN|^CONFIG_VIRTIO_PCI_LEGACY|^CONFIG_VIRTIO_MENU|^CONFIG_VIRTIO_BLK|^CONFIG_VIRTIO_CONSOLE|^CONFIG_VIRTIO_MMIO|^CONFIG_VIRTIO_INPUT|^CONFIG_HW_RANDOM_VIRTIO" "$KT/.config"
echo "=== stock config ==="
grep -E "^CONFIG_VIRTIO_PCI|^CONFIG_VIRTIO_PCI_MODERN|^CONFIG_VIRTIO_PCI_LEGACY|^CONFIG_VIRTIO_MENU|^CONFIG_VIRTIO_BLK|^CONFIG_VIRTIO_CONSOLE|^CONFIG_VIRTIO_MMIO" /mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36/kernel-arm64.stock.config
echo "=== modules.builtin virtio ==="
grep virtio "$KT/modules.builtin" 2>/dev/null | head -20
echo "=== modules-out virtio ==="
ls /mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36/modules-out-arm64/ | grep -i virtio
} > "$OUT" 2>&1
cat "$OUT"
