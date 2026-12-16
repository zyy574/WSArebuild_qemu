#!/bin/bash
# TK-2: adapt the TK-0 branch initrd (ramdisk) fstab for a PLAIN GSI system
# partition. The sdk default system.img is a super image (logical system/
# product/... partitions, avb=vbmeta) and TK-0's fstab relies on that;
# first-stage init then waits forever for super/vbmeta uevents when booted
# with a plain GSI ext4 system.img. Fix (branch initrd only):
#   system -> PCI-direct 0000:00:03.0/by-name/system (same pattern TK-0
#             already uses for vendor 07.0), no logical, no avb
#   drop product/system_dlkm/system_ext logical lines (not in GSI layout)
#   keep data/metadata/zram lines byte-identical
# Modules, bootconfig trailer ([blob][size][csum]["#BOOTCONFIG\n"]) preserved.
# Idempotent. Prereqs: WSL with lz4, python3.
set -eu
REPO=${WSAREBUILD_ROOT:?set WSAREBUILD_ROOT}/output/p0/branches/gsi-ksu
python3 - "$REPO" <<'PYEOF'
import os, struct, subprocess, sys
repo = sys.argv[1]
src = os.path.join(repo, 'image/initrd.img')
orig = open(src, 'rb').read()
assert orig.endswith(b'#BOOTCONFIG\n'), 'initrd missing bootconfig trailer'
tsz, tcsum = struct.unpack_from('<II', orig, len(orig) - 20)
trailer = orig[len(orig) - 20 - tsz:]
assert sum(trailer[:tsz]) & 0xFFFFFFFF == tcsum, 'bootconfig trailer checksum mismatch'
raw = subprocess.run(['lz4', '-dc', src], capture_output=True).stdout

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
        entries.append((name, f, d[dataoff:dataoff+fs]))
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
        out += b'070701' + b''.join(b'%08x' % v for v in f) + nb
        out += b'\x00' * ((-len(out)) % 4)
        out += data
        out += b'\x00' * ((-len(out)) % 4)
        if name == 'TRAILER!!!':
            out += b'\x00' * ((-len(out)) % 512)
    return bytes(out)

# NOTE: a by-name/system path does NOT work here - the GSI image is a plain
# whole-device ext4 with no GPT partition named "system", so first-stage
# init's BlockDevInitializer waits forever for a "system" uevent (10s poll
# timeout loop -> reboot). The system drive is pinned at PCI 03.0 and probes
# first among the virtio-blk drives (vda in every observed boot), so mount
# the whole device directly.
SYS = '/dev/block/vda /system ext4 ro,barrier=1 wait,first_stage_mount'
VEN = '/dev/block/pci/pci0000:00/0000:00:07.0/by-name/vendor /vendor ext4 ro,barrier=1 wait,first_stage_mount'
DROP = {'/system', '/product', '/system_dlkm', '/system_ext', '/vendor'}

def patch_fstab(data):
    out = []
    for ln in data.decode().splitlines():
        parts = ln.split()
        mp = parts[1] if len(parts) > 1 else ''
        if mp in DROP:
            continue
        out.append(ln)
    return (SYS + '\n' + VEN + '\n' + '\n'.join(out) + '\n').encode()

entries = parse(raw)
print(f'[initrd] parsed {len(entries)} cpio entries')
new_entries = []
patched = False
for name, f, data in entries:
    if name == 'first_stage_ramdisk/fstab.ranchu':
        data = patch_fstab(data); patched = True
        print('[initrd] fstab patched for plain GSI system:')
        print(data.decode())
    new_entries.append((name, f, data))
assert patched, 'fstab.ranchu entry not found'
stream = emit(new_entries)
tmp = src + '.new'
with open(tmp, 'wb') as fh:
    fh.write(subprocess.run(['lz4', '-l', '-9', '-c'], input=stream, capture_output=True, check=True).stdout)
with open(tmp, 'ab') as fh:
    fh.write(trailer)
os.replace(tmp, src)
print(f'[initrd] rewritten: {len(stream)}B cpio -> {os.path.getsize(src)}B img (bootconfig trailer re-appended)')
PYEOF
echo INITRD-PATCH-DONE
