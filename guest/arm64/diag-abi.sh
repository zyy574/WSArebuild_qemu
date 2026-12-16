#!/bin/bash
KT=~/tk0build-arm64/kernel-common
OUT=/mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36/abi-diag.txt
{
echo "=== config ABI lines ==="
grep -E "ABI|TRIM_UNUSED|MODULE" "$KT/.config" | head -30
echo "=== Makefile abi_symbollist refs ==="
grep -n "abi_symbollist" "$KT/Makefile" | head -20
echo "=== android dir abi files ==="
ls "$KT/android/" 2>/dev/null | head -20
find "$KT/android" -name "*abi*" 2>/dev/null | head -20
echo "=== scripts abi ==="
grep -rn "abi_symbollist" "$KT/scripts/Makefile*" 2>/dev/null | head -10
ls -lh /mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36/kernel-ranchu-ksu-arm64 2>/dev/null
tail -5 ~/tk0build-arm64/build.log
} > "$OUT" 2>&1
cat "$OUT"
