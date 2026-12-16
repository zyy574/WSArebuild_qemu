#!/bin/bash
KT=~/tk0build-arm64/kernel-common
OUT=/mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36/virtio-diag2.txt
{
echo "=== vp_modern in vmlinux ==="
grep -a "vp_modern_config_vector" "$KT/vmlinux" >/dev/null 2>&1 && echo "string present in vmlinux" || echo "absent"
nm "$KT/vmlinux" 2>/dev/null | grep -i "vp_modern\|virtio_pci_modern" | head -10
echo "=== ModernDev obj built-in? ==="
find "$KT/drivers/virtio" -name "*modern*" | head -10
grep -rn "virtio_pci_modern_dev" "$KT/drivers/virtio/Makefile" | head
echo "=== abi_symbollist rule search ==="
grep -rln "abi_symbollist" "$KT/Makefile" "$KT/scripts/" 2>/dev/null | head -10
grep -rn "abi_symbollist" "$KT/scripts/Makefile.modpost" 2>/dev/null | head -10
echo "=== x86 stock config TRIM ==="
grep TRIM_UNUSED /mnt/f/WorkBuddy/WSArebuild/output/p0/branches/ksu-common/kernel-ranchu.stock.config || echo "(no TRIM line in x86 stock config)"
echo "=== protected symbol check in mod.c ==="
grep -n "exports protected symbol" "$KT/kernel/module/main.c" "$KT/kernel/module.c" 2>/dev/null | head -3
grep -rn "is_symbol_protected\|symbol_protected" "$KT/kernel/module/" 2>/dev/null | head -8
} > "$OUT" 2>&1
cat "$OUT"
