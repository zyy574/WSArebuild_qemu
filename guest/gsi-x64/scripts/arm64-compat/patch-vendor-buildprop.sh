#!/bin/bash
set -euo pipefail
IMG="$1"
if [ ! -f "$IMG" ]; then echo "missing vendor image $IMG"; exit 2; fi
WORK=$(mktemp -d /var/tmp/vendorpatch.XXXXXX)
cleanup(){ rm -rf "$WORK"; }
trap cleanup EXIT
# vendor image layout: 1MiB pad + 97MiB ext4 + 1MiB pad
dd if="$IMG" of="$WORK/vendor.ext4" bs=1M skip=1 count=97 status=none

patch_prop() {
  local guest_path="$1" prefix="$2" mode="$3" label="$4" out_name="$5"
  debugfs -R "dump $guest_path $WORK/$out_name.orig" "$WORK/vendor.ext4" >/dev/null 2>&1
  if [ ! -s "$WORK/$out_name.orig" ]; then echo "missing $guest_path"; exit 3; fi
  python3 - "$WORK/$out_name.orig" "$WORK/$out_name.new" "$prefix" <<'PY'
import sys
src,dst,prefix=sys.argv[1],sys.argv[2],sys.argv[3]
lines=open(src,'r',encoding='utf-8').read().splitlines()
out=[]
for line in lines:
    if line.startswith(prefix + 'product.cpu.abilist='):
        line=prefix + 'product.cpu.abilist=x86_64,arm64-v8a'
    elif line.startswith(prefix + 'product.cpu.abilist32='):
        line=prefix + 'product.cpu.abilist32='
    elif line.startswith(prefix + 'product.cpu.abilist64='):
        line=prefix + 'product.cpu.abilist64=x86_64,arm64-v8a'
    out.append(line)
open(dst,'w',encoding='utf-8',newline='\n').write('\n'.join(out)+'\n')
PY
  cat >> "$WORK/cmds" <<EOF
rm $guest_path
write $WORK/$out_name.new $guest_path
sif $guest_path mode $mode
sif $guest_path uid 0
sif $guest_path gid 0
ea_set $guest_path security.selinux "u:object_r:$label:s0"
EOF
}
: > "$WORK/cmds"
patch_prop /build.prop ro.vendor. 0100644 vendor_file buildprop
patch_prop /odm/etc/build.prop ro.odm. 0100600 vendor_configs_file odm_buildprop

debugfs -w -f "$WORK/cmds" "$WORK/vendor.ext4" > "$WORK/debugfs.log" 2>&1 || { cat "$WORK/debugfs.log" | tail -30; exit 3; }
e2fsck -fy "$WORK/vendor.ext4" > "$WORK/e2fsck.log" 2>&1 || rc=$?
rc=${rc:-0}
if [ "$rc" -gt 1 ]; then echo "e2fsck rc=$rc"; tail -30 "$WORK/e2fsck.log"; exit 4; fi
dd if="$WORK/vendor.ext4" of="$IMG" bs=1M seek=1 conv=notrunc status=none
echo "vendor patched; size=$(stat -c%s "$IMG")"
debugfs -R "dump /build.prop $WORK/build.prop.check" "$WORK/vendor.ext4" >/dev/null 2>&1
debugfs -R "dump /odm/etc/build.prop $WORK/odm.build.prop.check" "$WORK/vendor.ext4" >/dev/null 2>&1
grep -nE "abilist" "$WORK/build.prop.check" "$WORK/odm.build.prop.check"
echo OK