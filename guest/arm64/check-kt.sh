#!/bin/bash
OUT=/mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36/kt-check.txt
{
echo "WORK ls:"
ls -la ~/tk0build-arm64/ | head -20
echo "KT ls:"
ls ~/tk0build-arm64/kernel-common/ | head -30
echo "KT count: $(ls ~/tk0build-arm64/kernel-common/ | wc -l)"
echo "drivers exists: $(test -d ~/tk0build-arm64/kernel-common/drivers && echo YES || echo NO)"
echo "tarball top entries:"
tar -tzf ~/tk0build-arm64/arm64-stock.tar.gz | head -8
echo "tarball has Makefile at root: $(tar -tzf ~/tk0build-arm64/arm64-stock.tar.gz | grep -cx Makefile)"
} > "$OUT" 2>&1
cat "$OUT"
