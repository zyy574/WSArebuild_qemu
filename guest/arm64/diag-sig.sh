#!/bin/bash
KT=~/tk0build-arm64/kernel-common
OUT=/mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36/sig-diag.txt
KO=/mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36/modules-out-arm64/virtio_pci_modern_dev.ko
{
echo "=== ko signature section ==="
aarch64-linux-gnu-readelf -S "$KO" 2>/dev/null | grep -i "sig\|modinfo" || readelf -S "$KO" 2>/dev/null | grep -i sig || true
python3 - "$KO" <<'PYEOF'
import sys
d = open(sys.argv[1],'rb').read()
magic = bytes.fromhex('c343a5411b7f4c74')
i = d.rfind(magic)
print("module sig magic at:", i, "len:", len(d), "sig present:", i > 0)
PYEOF
echo "=== other ko sig check (virtio_blk) ==="
python3 - /mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36/modules-out-arm64/virtio_blk.ko <<'PYEOF'
import sys
d = open(sys.argv[1],'rb').read()
magic = bytes.fromhex('c343a5411b7f4c74')
print("sig present:", d.rfind(magic) > 0)
PYEOF
echo "=== config sig lines ==="
grep -E "^CONFIG_MODULE_SIG" "$KT/.config"
grep -E "SYSTEM_TRUSTED_KEYS|MODULE_SIG_KEY" "$KT/.config" | head -5
echo "=== sig_ok logic ==="
grep -n "sig_ok" "$KT/kernel/module/main.c" | head -12
echo "=== build log sign lines ==="
grep -i "sign" ~/tk0build-arm64/build.log | head -8
ls "$KT/certs/" 2>/dev/null | head
} > "$OUT" 2>&1
cat "$OUT"
