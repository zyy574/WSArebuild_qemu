#!/bin/bash
# R158 follow-up: build vendor-raw36.img (whole-disk ext4 vendor for /dev/block/vdb):
#  - stock vendor partition fs as base
#  - our KernelSU-kernel modules (kept-set + depmod, TK-0 method)
#  - delete /etc/permissions/android.hardware.uwb.xml (x64 TK-2 UWB fix)
#  - add p0-keyguard service (cmd lock_settings set-disabled + uwb disable at boot_completed)
set -eu
W=/mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36
STAGE=$W/stage-vendor36
REL=6.6.66-android15-8-gd0c43a640eab-ab13812146-4k
rm -rf "$STAGE"; mkdir -p "$STAGE/all" "$STAGE/vendor-out"
echo "[vendor36] collecting/stripping modules"
cp "$W/modules-out-arm64"/*.ko "$STAGE/all/"
if command -v llvm-strip >/dev/null; then find "$STAGE/all" -name '*.ko' -exec llvm-strip -d {} +
elif command -v aarch64-linux-gnu-strip >/dev/null; then find "$STAGE/all" -name '*.ko' -exec aarch64-linux-gnu-strip -d {} +
else echo "[vendor36] WARN no strip tool, modules unstripped"; fi
# Sign stripped copies (GKI protected-export check requires sig_ok on arm64;
# kernel embeds certs/signing_key.x509 from the same build key).
KT=$HOME/tk0build-arm64/kernel-common
if [ -x "$KT/scripts/sign-file" ] && [ -f "$KT/certs/signing_key.pem" ]; then
  for ko in "$STAGE/all"/*.ko; do "$KT/scripts/sign-file" sha1 "$KT/certs/signing_key.pem" "$KT/certs/signing_key.x509" "$ko"; done
  echo "[vendor36] signed $(ls "$STAGE/all"/*.ko | wc -l) modules with build key"
else
  echo "[vendor36] ERROR sign-file/key missing" >&2; exit 1
fi
cp "$W/vendor-part36.img" "$W/vendor-raw36.img"
VP="$W/vendor-raw36.img"

python3 - "$STAGE/all" "$STAGE" "$VP" "$REL" <<'PYEOF'
import os, subprocess, sys, shutil
alldir, stage, vp, rel0 = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
subprocess.run(['debugfs', '-R', 'dump /lib/modules/modules.load ' + os.path.join(stage, 'stock.load'), vp], capture_output=True)
load = [l.strip() for l in open(os.path.join(stage, 'stock.load')) if l.strip()]
kept, dropped = [], []
for name in load:
    (kept if os.path.exists(os.path.join(alldir, name)) else dropped).append(name)
if os.path.exists(os.path.join(alldir, 'rfkill.ko')) and 'rfkill.ko' not in kept:
    kept.insert(0, 'rfkill.ko')
    print('[vendor36] rfkill.ko added (cfg80211 dependency)')
print(f'[vendor36] kept={len(kept)} dropped={len(dropped)}: {dropped}')
dmall = os.path.join(stage, 'depmod-all')
os.makedirs(os.path.join(dmall, 'lib/modules', rel0), exist_ok=True)
for fn in os.listdir(alldir):
    shutil.copy(os.path.join(alldir, fn), os.path.join(dmall, 'lib/modules', rel0, fn))
subprocess.run(['depmod', '-b', dmall, rel0], check=True)
depmap = {}
for line in open(os.path.join(dmall, 'lib/modules', rel0, 'modules.dep')):
    if ':' in line:
        m, ds = line.split(':', 1)
        depmap[os.path.basename(m.strip())] = [os.path.basename(d.strip()) for d in ds.split() if d.strip()]
closure = set(kept); stack = list(kept)
while stack:
    cur = stack.pop()
    for d in depmap.get(cur, []):
        if d not in closure and os.path.exists(os.path.join(alldir, d)):
            closure.add(d); stack.append(d)
added = sorted(closure - set(kept))
if added:
    print(f'[vendor36] dep closure additions: {added}')
    kept = added + [k for k in kept if k not in added]
open(os.path.join(stage, 'vendor-out/modules.load'), 'w').write('\n'.join(kept) + '\n')
open(os.path.join(stage, 'vendor-out/kept.txt'), 'w').write('\n'.join(kept))
open(os.path.join(stage, 'vendor-out/dropped.txt'), 'w').write('\n'.join(dropped))
dm = os.path.join(stage, 'depmod-vendor')
os.makedirs(os.path.join(dm, 'lib/modules', rel0), exist_ok=True)
for name in kept:
    shutil.copy(os.path.join(alldir, name), os.path.join(dm, 'lib/modules', rel0, name))
subprocess.run(['depmod', '-b', dm, rel0], check=True)
for fn in ('modules.dep', 'modules.alias', 'modules.softdep'):
    src = os.path.join(dm, 'lib/modules', rel0, fn)
    if os.path.exists(src):
        shutil.copy(src, os.path.join(stage, 'vendor-out', fn))
print('[vendor36] depmod data generated')
PYEOF

cat > "$STAGE/p0-keyguard.sh" <<'EOF'
#!/vendor/bin/sh
cmd lock_settings set-disabled --user 0 true
cmd uwb disable-uwb
[ -x /data/adb/ksud ] && /data/adb/ksud debug mark refresh
EOF
debugfs -R "dump /etc/init/hw/init.ranchu.rc $STAGE/init.ranchu.rc" "$VP" >/dev/null 2>&1
cat >> "$STAGE/init.ranchu.rc" <<'EOF'

on property:sys.boot_completed=1
    start p0-keyguard

service p0-keyguard /vendor/bin/sh /etc/init/p0-keyguard.sh
    user root
    group root
    oneshot
    disabled
EOF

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
  echo "rm /etc/permissions/android.hardware.uwb.xml"
  echo "write $STAGE/p0-keyguard.sh /etc/init/p0-keyguard.sh"
  echo "sif /etc/init/p0-keyguard.sh mode 0100755"
  echo "ea_set /etc/init/p0-keyguard.sh security.selinux u:object_r:vendor_file:s0"
  echo "rm /etc/init/hw/init.ranchu.rc"
  echo "write $STAGE/init.ranchu.rc /etc/init/hw/init.ranchu.rc"
  echo "sif /etc/init/hw/init.ranchu.rc mode 0100644"
  echo "ea_set /etc/init/hw/init.ranchu.rc security.selinux u:object_r:vendor_file:s0"
} > "$STAGE/debugfs.cmds"
debugfs -w "$VP" < "$STAGE/debugfs.cmds" > "$STAGE/debugfs.log" 2>&1 || true
grep -iE "error|not found|permission" "$STAGE/debugfs.log" | head -10 || true
e2fsck -fy "$VP" 2>&1 | tail -2
echo "[vendor36] verify:"
debugfs -R "stat /etc/permissions/android.hardware.uwb.xml" "$VP" 2>/dev/null | head -2 || true
debugfs -R "stat /etc/init/p0-keyguard.sh" "$VP" 2>/dev/null | head -3 || true
debugfs -R "cat /etc/init/p0-keyguard.sh" "$VP" 2>/dev/null || true
debugfs -R "cat /lib/modules/modules.load" "$VP" 2>/dev/null | head -25
ls -l "$VP"
echo VENDOR36-DONE
