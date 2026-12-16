#!/bin/bash
# TK-0: build a branch initrd from a stock emulator ramdisk.img.
#
# Why: stock first_stage_ramdisk/fstab.ranchu mounts vendor via "logical"
# (dynamic partitions under the `super` device). Our QEMU attaches system and
# vendor as separate virtio-blk drives (no super), so first-stage init fails
# with "Failed to create devices required for first stage mount" and reboots
# in a loop. The fix (same as mainline initrd-36s3) replaces the two logical
# vendor lines with a direct PCI by-name vendor entry.
#
# Input ramdisk.img is TWO concatenated LZ4-legacy frames (generic + vendor
# fragment cpios). lz4 -dc outputs both concatenated cpios; GNU cpio extracts
# across the trailer, so all entries land in one tree. Repack as one newc cpio
# compressed with a single LZ4 legacy frame (lz4 -l -9), matching initrd-36s3.
#
# Usage: bash make-branch-initrd.sh <stock ramdisk.img> <out initrd.img>
set -eu
SRC=$1
OUT=$2
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
cd "$TMP"
lz4 -dc "$SRC" | sudo cpio -idm --quiet
test -f first_stage_ramdisk/fstab.ranchu
python3 - <<'PYEOF'
p = 'first_stage_ramdisk/fstab.ranchu'
lines = open(p).read().splitlines()
out = []
for ln in lines:
    if ln.startswith('vendor ') and 'logical' in ln:
        continue  # drop both logical vendor entries (erofs + ext4)
    out.append(ln)
    if ln.startswith('system') and '/system' in ln and 'ext4' in ln:
        out.append('/dev/block/pci/pci0000:00/0000:00:07.0/by-name/vendor /vendor ext4 ro,barrier=1 wait,first_stage_mount')
open(p, 'w').write('\n'.join(out) + '\n')
print('fstab.ranchu patched')
PYEOF
grep -c 'by-name/vendor' first_stage_ramdisk/fstab.ranchu
if grep -E '^vendor .*logical' first_stage_ramdisk/fstab.ranchu; then
  echo 'ERROR: logical vendor lines remain' >&2; exit 1
fi
find . | sudo cpio -o -H newc --quiet | lz4 -l -9 > "$OUT"
ls -l "$OUT"
echo "entries in output:"
lz4 -dc "$OUT" | cpio -t --quiet 2>/dev/null | wc -l
echo MAKE-INITRD-DONE
