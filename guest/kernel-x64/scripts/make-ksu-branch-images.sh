#!/bin/bash
# TK-0: repack branch initrd + vendor with modules built by our toolchain.
#
# Why: kernel built with Ubuntu clang21 exports different modversions CRCs
# (module_layout et al.) than the stock ranchu kernel (Android clang18), so
# stock prebuilt .ko files are rejected ("disagrees about version of symbol
# module_layout", Exec format error) -> first-stage init cannot load
# virtio_blk -> boot loop. Fix: build the same modules from the same tree/
# config and swap them into both module locations (initrd first-stage and
# vendor second-stage), regenerating depmod data.
#
# Prereqs: WSL, kernel tree at ~/tk0build/kernel-common with `make modules`
# already built, kmod + fuse2fs installed, sudo passwordless (cpio mknod).
set -eu
REPO=${WSAREBUILD_ROOT:?set WSAREBUILD_ROOT}/output/p0/branches/ksu-common
KT=$HOME/tk0build/kernel-common
REL=6.6.66-android15-8-gb66429556fb8-ab13070261
VPART_SIZE=101711872
STAGE=$(mktemp -d)
VMNT=""
cleanup() {
  if [ -n "$VMNT" ]; then fusermount3 -u "$VMNT" 2>/dev/null || fusermount -u "$VMNT" 2>/dev/null || true; fi
  rm -rf "$STAGE"
}
trap cleanup EXIT

echo "[images] collecting built modules"
mkdir -p "$STAGE/all"
find "$KT" $HOME/tk0build/gfext -name '*.ko' 2>/dev/null | while read -r f; do cp "$f" "$STAGE/all/"; done
# Strip DWARF just like stock vendor modules (unstripped .ko are ~4-5x larger
# and overflow the nearly-full vendor partition when written via debugfs).
command -v llvm-strip >/dev/null && find "$STAGE/all" -name '*.ko' -exec llvm-strip -d {} + || echo "[images] WARN llvm-strip not found, modules unstripped"
ls "$STAGE/all" | wc -l
# basename collisions would silently overwrite; verify against unique basenames
dup=$(find "$KT" $HOME/tk0build/gfext -name '*.ko' -printf '%f\n' 2>/dev/null | sort | uniq -d)
if [ -n "$dup" ]; then echo "ERROR: duplicate module basenames: $dup" >&2; exit 1; fi

depmod_flat() {  # $1 = rootfs dir containing lib/modules/*.ko (flat Android style)
  local root=$1
  mkdir -p "$root/lib/modules/$REL"
  # depmod writes into lib/modules/$REL; use a staging copy to avoid polluting layout
  local stage="$STAGE/depmod-$RANDOM"
  mkdir -p "$stage/lib/modules/$REL"
  cp "$root"/lib/modules/*.ko "$stage/lib/modules/$REL/" 2>/dev/null || true
  depmod -b "$stage" "$REL"
  cp "$stage/lib/modules/$REL/modules.dep" "$root/lib/modules/modules.dep"
  cp "$stage/lib/modules/$REL/modules.alias" "$root/lib/modules/modules.alias"
  cp "$stage/lib/modules/$REL/modules.softdep" "$root/lib/modules/modules.softdep" 2>/dev/null || true
  rm -rf "$stage" "$root/lib/modules/$REL"
}

echo "[images] staging initrd (stock ramdisk + patched fstab + our modules)"
# Surgical repack: parse the concatenated cpios (generic + vendor fragment),
# replace fstab.ranchu + lib/modules/* contents, re-emit. (GNU cpio -i stops
# at the first trailer when reading concatenated archives from a pipe, and
# extracting device nodes needs root mknod; neither is needed here.)
python3 - "$REPO" "$STAGE" <<'PYEOF'
import os, subprocess, sys
repo, stage = sys.argv[1], sys.argv[2]
src = os.path.join(repo, 'image/ramdisk.img')
raw = subprocess.run(['lz4', '-dc', src], capture_output=True, check=True).stdout

def parse(d):
    off = 0; entries = []
    while True:
        i = d.find(b'070701', off)
        if i < 0: break
        f = [int(d[i+6+j*8:i+14+j*8], 16) for j in range(13)]
        ns, fs = f[11], f[6]
        name = d[i+110:i+110+ns-1].decode()
        dataoff = i + 110 + ns
        dataoff += (-dataoff) % 4
        data = d[dataoff:dataoff+fs]
        entries.append((name, f, data))
        off = dataoff + fs
        off += (-off) % 4
    return entries

def emit(entries):
    out = bytearray()
    for name, f, data in entries:
        f = list(f)
        f[6] = len(data)
        nb = name.encode() + b'\x00'
        f[11] = len(nb)
        hdr = b'070701' + b''.join(b'%08x' % v for v in f)
        out += hdr + nb
        out += b'\x00' * ((-len(out)) % 4)
        out += data
        out += b'\x00' * ((-len(out)) % 4)
        if name == 'TRAILER!!!':
            out += b'\x00' * ((-len(out)) % 512)
    return bytes(out)

entries = parse(raw)
print(f'[images] parsed {len(entries)} cpio entries')
def patch_fstab(data):
    lines = data.decode().splitlines()
    out = []
    for ln in lines:
        if ln.startswith('vendor ') and 'logical' in ln:
            continue
        out.append(ln)
        parts = ln.split()
        if len(parts) >= 2 and parts[0] == 'system' and parts[1] == '/system' and 'ext4' in ln:
            out.append('/dev/block/pci/pci0000:00/0000:00:07.0/by-name/vendor /vendor ext4 ro,barrier=1 wait,first_stage_mount')
    return ('\n'.join(out) + '\n').encode()

allmod = os.path.join(stage, 'all')
new_entries = []
for name, f, data in entries:
    if name == 'first_stage_ramdisk/fstab.ranchu':
        data = patch_fstab(data); print('[images] fstab patched')
    elif name.startswith('lib/modules/') and name.endswith('.ko'):
        p = os.path.join(allmod, os.path.basename(name))
        assert os.path.exists(p), f'missing our build for {name}'
        data = open(p, 'rb').read()
    new_entries.append((name, f, data))
# regenerate depmod data for the (new) module set
import tempfile, shutil
dmstage = os.path.join(stage, 'depmod-initrd')
os.makedirs(os.path.join(dmstage, 'lib/modules/6.6.66-android15-8-gb66429556fb8-ab13070261'), exist_ok=True)
for name, f, data in new_entries:
    if name.startswith('lib/modules/') and name.endswith('.ko'):
        open(os.path.join(dmstage, 'lib/modules/6.6.66-android15-8-gb66429556fb8-ab13070261', os.path.basename(name)), 'wb').write(data)
    if name in ('lib/modules/modules.load', 'lib/modules/modules.blocklist'):
        pass
subprocess.run(['depmod', '-b', dmstage, '6.6.66-android15-8-gb66429556fb8-ab13070261'], check=True)
depdir = os.path.join(dmstage, 'lib/modules/6.6.66-android15-8-gb66429556fb8-ab13070261')
depmap = {fn: open(os.path.join(depdir, fn), 'rb').read()
          for fn in ('modules.dep', 'modules.alias', 'modules.softdep') if os.path.exists(os.path.join(depdir, fn))}
final = []
for name, f, data in new_entries:
    bn = os.path.basename(name)
    if bn in depmap:
        data = depmap.pop(bn)
    final.append((name, f, data))
assert not depmap, f'unconsumed depmod files: {depmap.keys()}'
stream = emit(final)
outp = os.path.join(repo, 'image/initrd.img.new')
with open(outp, 'wb') as fh:
    fh.write(subprocess.run(['lz4', '-l', '-9', '-c'], input=stream, capture_output=True, check=True).stdout)
# Append the bootconfig trailer from the mainline s3 initrd (blob + LE32 size +
# LE32 checksum + "#BOOTCONFIG\n"). Without it /proc/bootconfig is empty,
# androidboot.boot_devices is missing, ExtraBootDevices() lacks the system
# drive (03.0), is_boot_device(super)=false, the generic by-name symlink is
# never created and first-stage init dies at realpath(/dev/block/by-name/super).
import struct
s3 = open(os.environ['WSAREBUILD_ROOT'] + '/output/p0/api36/initrd-36s3', 'rb').read()
assert s3.endswith(b'#BOOTCONFIG\n')
tsz, tcsum = struct.unpack_from('<II', s3, len(s3) - 20)
trailer = s3[len(s3) - 20 - tsz:]
assert sum(trailer[:tsz]) & 0xFFFFFFFF == tcsum
with open(outp, 'ab') as fh:
    fh.write(trailer)
print(f'[images] initrd rewritten: {len(stream)}B cpio -> {os.path.getsize(outp)}B img (bootconfig trailer appended)')
PYEOF
mv "$REPO/image/initrd.img" "$REPO/image/initrd.img.stockbak" 2>/dev/null || true
mv "$REPO/image/initrd.img.new" "$REPO/image/initrd.img"
echo "[images] initrd.img rebuilt: $(stat -c%s "$REPO/image/initrd.img") bytes"

echo "[images] staging vendor (branch copy, our modules in /lib/modules)"
cp "${WSAREBUILD_ROOT:?set WSAREBUILD_ROOT}/output/p0/api36/vendor-patched120.img" "$STAGE/vendor.img"
dd if="$STAGE/vendor.img" of="$STAGE/vp.img" bs=1M skip=1 status=none
truncate -s $VPART_SIZE "$STAGE/vp.img"
# Decide kept/dropped from stock modules.load; generate depmod data for kept set.
python3 - "$STAGE/all" "$STAGE" <<'PYEOF'
import os, subprocess, sys
alldir, stage = sys.argv[1], sys.argv[2]
subprocess.run(['debugfs', '-R', 'dump /lib/modules/modules.load ' + os.path.join(stage, 'stock.load'), os.path.join(stage, 'vp.img')], capture_output=True)
load = [l.strip() for l in open(os.path.join(stage, 'stock.load')) if l.strip()]
kept, dropped = [], []
for name in load:
    (kept if os.path.exists(os.path.join(alldir, name)) else dropped).append(name)
# rfkill.ko is =m in both stock and our config but absent from stock
# modules.load (stock dlkm loads it as cfg80211 dep from system_dlkm);
# our vendor has no system_dlkm rfkill, so ship it explicitly before cfg80211.
if os.path.exists(os.path.join(alldir, 'rfkill.ko')) and 'rfkill.ko' not in kept:
    kept.insert(0, 'rfkill.ko')
    print('[images] rfkill.ko added to kept set (cfg80211 dependency)')
print(f'[images] vendor kept={len(kept)} dropped={len(dropped)}: {dropped}')
# Dependency closure: stock kernels have some deps built-in (=y) that our config
# builds as =m (rfkill, libarc4, ...). Expand kept set over the full depmod graph.
rel0 = '6.6.66-android15-8-gb66429556fb8-ab13070261'
dmall = os.path.join(stage, 'depmod-all')
os.makedirs(os.path.join(dmall, 'lib/modules', rel0), exist_ok=True)
import shutil as _sh
for fn in os.listdir(alldir):
    _sh.copy(os.path.join(alldir, fn), os.path.join(dmall, 'lib/modules', rel0, fn))
subprocess.run(['depmod', '-b', dmall, rel0], capture_output=True)
depmap = {}
for line in open(os.path.join(dmall, 'lib/modules', rel0, 'modules.dep')):
    if ':' in line:
        m, ds = line.split(':', 1)
        depmap[os.path.basename(m.strip())] = [os.path.basename(d.strip()) for d in ds.split() if d.strip()]
closure = set(kept)
stack = list(kept)
while stack:
    cur = stack.pop()
    for d in depmap.get(cur, []):
        if d not in closure and os.path.exists(os.path.join(alldir, d)):
            closure.add(d); stack.append(d)
added = sorted(closure - set(kept))
if added:
    print(f'[images] dep closure additions: {added}')
    kept = [k for k in kept] + added
    # rfkill/libarc4 must load before their dependents: put additions first
    kept = added + [k for k in kept if k not in added]
os.makedirs(os.path.join(stage, 'vendor-out'), exist_ok=True)
open(os.path.join(stage, 'vendor-out/modules.load'), 'w').write('\n'.join(kept) + '\n')
open(os.path.join(stage, 'vendor-out/kept.txt'), 'w').write('\n'.join(kept))
open(os.path.join(stage, 'vendor-out/dropped.txt'), 'w').write('\n'.join(dropped))
rel = '6.6.66-android15-8-gb66429556fb8-ab13070261'
dm = os.path.join(stage, 'depmod-vendor')
os.makedirs(os.path.join(dm, 'lib/modules', rel), exist_ok=True)
for name in kept:
    subprocess.run(['cp', os.path.join(alldir, name), os.path.join(dm, 'lib/modules', rel, name)], check=True)
subprocess.run(['depmod', '-b', dm, rel], check=True)
for fn in ('modules.dep', 'modules.alias', 'modules.softdep'):
    src = os.path.join(dm, 'lib/modules', rel, fn)
    if os.path.exists(src):
        subprocess.run(['cp', src, os.path.join(stage, 'vendor-out', fn)], check=True)
print('[images] vendor depmod data generated')
PYEOF
# Apply via debugfs batch. Preserve stock labeling: mode 0100644 + vendor_file context.
{
  while read -r name; do [ -n "$name" ] && echo "rm /lib/modules/$name"; done < "$STAGE/vendor-out/dropped.txt"
  while read -r name; do
    [ -n "$name" ] || continue
    echo "rm /lib/modules/$name"
    echo "write $STAGE/all/$name /lib/modules/$name"
    echo "sif /lib/modules/$name mode 0100644"
    echo "ea_set /lib/modules/$name security.selinux u:object_r:vendor_file:s0"
  done < "$STAGE/vendor-out/kept.txt"
  for fn in modules.load modules.dep modules.alias modules.softdep; do
    [ -f "$STAGE/vendor-out/$fn" ] || continue
    echo "rm /lib/modules/$fn"
    echo "write $STAGE/vendor-out/$fn /lib/modules/$fn"
    echo "sif /lib/modules/$fn mode 0100644"
    echo "ea_set /lib/modules/$fn security.selinux u:object_r:vendor_file:s0"
  done
} > "$STAGE/debugfs.cmds"
debugfs -w "$STAGE/vp.img" < "$STAGE/debugfs.cmds" > "$STAGE/debugfs.log" 2>&1 || true
grep -iE "error|not found|permission" "$STAGE/debugfs.log" | head -10 || true
e2fsck -fy "$STAGE/vp.img" 2>&1 | tail -2
dd if="$STAGE/vp.img" of="$STAGE/vendor.img" bs=1M seek=1 conv=notrunc status=none
rm -f "$REPO/image/vendor.img"   # break hardlink to api36 original
cp "$STAGE/vendor.img" "$REPO/image/vendor.img"
echo "[images] vendor.img rebuilt: $(stat -c%s "$REPO/image/vendor.img") bytes"
echo IMAGES-DONE
