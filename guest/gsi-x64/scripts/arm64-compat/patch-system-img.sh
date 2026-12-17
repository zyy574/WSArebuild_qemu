#!/bin/bash
set -euo pipefail
IMG="$1"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
STAGING="$SCRIPT_DIR/staging"
if [ ! -f "$IMG" ]; then echo "missing image $IMG"; exit 2; fi
if [ ! -f "$STAGING/system/lib64/libndk_translation.so" ]; then echo "missing staging libndk_translation.so"; exit 2; fi
python3 "$SCRIPT_DIR/patch-ndk-restorer.py" "$STAGING/system/lib64/libndk_translation.so"
WORK=$(mktemp -d /var/tmp/arm64patch.XXXXXX)
cleanup(){ rm -rf "$WORK"; }
trap cleanup EXIT

# 1) dump and modify /system/build.prop
debugfs -R "dump /system/build.prop $WORK/build.prop.orig" "$IMG" >/dev/null 2>&1
python3 - "$WORK/build.prop.orig" "$WORK/build.prop.new" <<'PY'
import sys, re
src, dst = sys.argv[1], sys.argv[2]
lines = open(src, 'r', encoding='utf-8').read().splitlines()
out=[]
have_bridge=False; have_exec=False; have_isa64=False; have_isa32=False
for line in lines:
    if line.startswith('ro.system.product.cpu.abilist='):
        line = 'ro.system.product.cpu.abilist=x86_64,x86,arm64-v8a'
    elif line.startswith('ro.system.product.cpu.abilist32='):
        line = 'ro.system.product.cpu.abilist32=x86'
    elif line.startswith('ro.system.product.cpu.abilist64='):
        line = 'ro.system.product.cpu.abilist64=x86_64,arm64-v8a'
    elif line.startswith('ro.dalvik.vm.native.bridge='):
        line = 'ro.dalvik.vm.native.bridge=libndk_translation.so'; have_bridge=True
    elif line.startswith('ro.enable.native.bridge.exec='):
        line = 'ro.enable.native.bridge.exec=1'; have_exec=True
    elif line.startswith('ro.dalvik.vm.isa.arm64='):
        line = 'ro.dalvik.vm.isa.arm64=x86_64'; have_isa64=True
    elif line.startswith('ro.dalvik.vm.isa.arm='):
        line = 'ro.dalvik.vm.isa.arm=x86'; have_isa32=True
    out.append(line)
if not have_bridge: out.append('ro.dalvik.vm.native.bridge=libndk_translation.so')
if not have_exec: out.append('ro.enable.native.bridge.exec=1')
if not have_isa64: out.append('ro.dalvik.vm.isa.arm64=x86_64')
if not have_isa32: out.append('ro.dalvik.vm.isa.arm=x86')
open(dst,'w',encoding='utf-8',newline='\n').write('\n'.join(out)+'\n')
PY

CMDS="$WORK/debugfs.cmds"
{
  # directories
  for d in /system/lib64/arm64 /system/bin/arm64 /system/etc/binfmt_misc; do
    if ! debugfs -R "stat $d" "$IMG" 2>/dev/null | grep -q "Type: directory"; then
      echo "mkdir $d"
    fi
  done
  echo "sif /system/lib64/arm64 mode 040755"
  echo "sif /system/lib64/arm64 uid 0"
  echo "sif /system/lib64/arm64 gid 0"
  echo "ea_set /system/lib64/arm64 security.selinux \"u:object_r:system_lib_file:s0\""
  echo "sif /system/bin/arm64 mode 040755"
  echo "sif /system/bin/arm64 uid 0"
  echo "sif /system/bin/arm64 gid 2000"
  echo "ea_set /system/bin/arm64 security.selinux \"u:object_r:system_file:s0\""
  echo "sif /system/etc/binfmt_misc mode 040755"
  echo "sif /system/etc/binfmt_misc uid 0"
  echo "sif /system/etc/binfmt_misc gid 0"
  echo "ea_set /system/etc/binfmt_misc security.selinux \"u:object_r:system_file:s0\""

  # helper to add/replace a regular file
  addfile() {
    local src="$1" dest="$2" mode="$3" uid="$4" gid="$5" label="$6"
    echo "rm $dest"
    echo "write $src $dest"
    echo "sif $dest mode $mode"
    echo "sif $dest uid $uid"
    echo "sif $dest gid $gid"
    echo "ea_set $dest security.selinux \"u:object_r:$label:s0\""
  }

  for f in "$STAGING"/system/lib64/libndk_translation*.so "$STAGING"/system/lib64/libberberis_exec_region.so; do
    b=$(basename "$f"); addfile "$f" "/system/lib64/$b" 0100644 0 0 system_lib_file
  done
  for f in "$STAGING"/system/lib64/arm64/*; do
    b=$(basename "$f"); addfile "$f" "/system/lib64/arm64/$b" 0100644 0 0 system_lib_file
  done
  addfile "$STAGING/system/bin/ndk_translation_program_runner_binfmt_misc_arm64" /system/bin/ndk_translation_program_runner_binfmt_misc_arm64 0100755 0 2000 system_file
  for f in "$STAGING"/system/bin/arm64/*; do
    b=$(basename "$f"); addfile "$f" "/system/bin/arm64/$b" 0100755 0 2000 system_file
  done
  addfile "$STAGING/system/etc/init/ndk_translation.rc" /system/etc/init/ndk_translation.rc 0100644 0 0 system_file
  for b in ld.config.arm.txt ld.config.arm64.txt cpuinfo.arm.txt cpuinfo.arm64.txt; do
    addfile "$STAGING/system/etc/$b" "/system/etc/$b" 0100644 0 0 system_file
  done
  for f in "$STAGING"/system/etc/binfmt_misc/*; do
    b=$(basename "$f"); addfile "$f" "/system/etc/binfmt_misc/$b" 0100644 0 0 system_file
  done
  addfile "$WORK/build.prop.new" /system/build.prop 0100600 0 0 system_file
} > "$CMDS"

echo "debugfs commands: $(wc -l < "$CMDS")"
debugfs -w -f "$CMDS" "$IMG" > "$WORK/debugfs.log" 2>&1 || { echo "debugfs failed"; cat "$WORK/debugfs.log" | tail -50; exit 3; }
if grep -iE "^(mkdir|write|rm|ea_set|sif).*: (File exists|No such|Is a directory|Invalid|Permission|Usage)" "$WORK/debugfs.log" >/dev/null; then
  echo "debugfs warnings:"; grep -iE "error|failed|File exists|No such|Invalid" "$WORK/debugfs.log" | tail -50 || true
fi
e2fsck -fy "$IMG" > "$WORK/e2fsck.log" 2>&1 || rc=$?
rc=${rc:-0}
if [ "$rc" -gt 1 ]; then echo "e2fsck rc=$rc"; tail -50 "$WORK/e2fsck.log"; exit 4; fi
echo "e2fsck rc=$rc"
debugfs -R "stats" "$IMG" 2>/dev/null | grep -E "Free blocks|Free inodes|Filesystem state"
debugfs -R "stat /system/build.prop" "$IMG" 2>/dev/null | head -8
debugfs -R "ea_list /system/build.prop" "$IMG" 2>/dev/null | tail -3
echo OK