#!/bin/bash
KT=~/tk0build-arm64/kernel-common
OUT=/mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36/sig-diag2.txt
{
echo "=== certs dir ==="
ls -la "$KT/certs/" | head -30
echo "=== build.log sign-file/openssl ==="
grep -iE "sign-file|openssl|signing_key|extract-cert" ~/tk0build-arm64/build.log | head -15
echo "=== Makefile.modfinal sign logic ==="
grep -n "sign" "$KT/scripts/Makefile.modfinal" | head -20
echo "=== main.c sig_ok context 2075-2100 ==="
sed -n '2075,2100p' "$KT/kernel/module/main.c"
echo "=== protected export list source ==="
grep -rn "gki_is_module_protected_export" "$KT/kernel/module/" "$KT/include/" 2>/dev/null | head -8
grep -rln "protected.*exports\|module_protected" "$KT/android/" 2>/dev/null | head -5
ls "$KT/android/" | grep -i protected | head
} > "$OUT" 2>&1
cat "$OUT"
