#!/bin/bash
# TK-0: build kernel-ranchu-ksu (AOSP kernel/common android15-6.6 @ b66429556fb8
# + KernelSU v3.3.2 built-in + CONFIG_KSU_X86_PATCH_SYSCALL_DISPATCHER=y).
#
# Runs inside WSL Ubuntu. Idempotent: downloads/extracts are skipped when present.
# Env: KSU_BUILD_DIR (default ~/tk0build), KSU_JOBS (default nproc)
#
# Patches applied to the pristine tree (recorded in kernel-build-record.txt):
#  1. drivers/kernelsu/ copied from KernelSU v3.3.2 kernel/ + drivers/Makefile
#     obj-$(CONFIG_KSU) += kernelsu/ + drivers/Kconfig source line (setup.sh method)
#  2. drivers/kernelsu/Kbuild: fallback -DKSU_VERSION=16 -> 32767 (tarball has no
#     .git; must match v3.3.2 release/manager version 32767)
#  3. tools/lib/bpf/libbpf.c: (char*) cast for strchr (host gcc15 -Werror)
#  4. .config: LOCALVERSION="-android15-8-gb66429556fb8-ab13070261",
#     LOCALVERSION_AUTO off (kernelrelease must match stock exactly so the
#     vendor .ko modules (vermagic+CRC) still load), KSU=y,
#     KSU_X86_PATCH_SYSCALL_DISPATCHER=y (6.6 x86_64 dispatch is switch-based,
#     sys_call_table unused; KSU patches x64_sys_call to restore table dispatch),
#     WERROR/KVM_WERROR off (host clang21 vs stock Android clang18 diagnostics)
set -eu
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
KSU_PKG=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
WORK=${KSU_BUILD_DIR:-$HOME/tk0build}
OUT=${KSU_OUT_DIR:-$WORK/out}
KT=$WORK/kernel-common
SRC_COMMIT=b66429556fb8
EXPECTED_RELEASE=6.6.66-android15-8-gb66429556fb8-ab13070261
mkdir -p "$WORK" "$OUT"
cd "$WORK"

BUNDLED_KERNEL_TAR=${KERNEL_COMMON_TAR:-$KSU_PKG/upstream/kernel-common-$SRC_COMMIT.tar.gz}
if [ -f "$BUNDLED_KERNEL_TAR" ]; then
  cp -f "$BUNDLED_KERNEL_TAR" kernel-common.tar.gz
elif [ ! -f kernel-common.tar.gz ]; then
  echo "[ksu-build] downloading kernel/common @ $SRC_COMMIT"
  curl -sL -o kernel-common.tar.gz "https://android.googlesource.com/kernel/common/+archive/$SRC_COMMIT.tar.gz"
fi
if [ ! -d "$KT" ]; then
  echo "[ksu-build] extracting (to native fs, fast)"
  mkdir -p "$KT"
  tar -xzf kernel-common.tar.gz -C "$KT"
fi
cd "$KT"

echo "[ksu-build] integrating KernelSU v3.3.2"
KSU_SRC=$KSU_PKG/src/KernelSU-3.3.2
KS_SRC=$KSU_SRC/kernel
test -d "$KS_SRC"
if [ ! -e drivers/kernelsu ]; then cp -r "$KS_SRC" drivers/kernelsu; rm -rf drivers/kernelsu/.vscode; fi
# kernel/include/uapi is a symlink to ../../uapi in the tarball; copying kernel/
# alone breaks it. Replace with a real copy of the uapi headers.
rm -f drivers/kernelsu/include/uapi
cp -r "$KSU_SRC/uapi" drivers/kernelsu/include/uapi
grep -q "kernelsu" drivers/Makefile || printf "\nobj-\$(CONFIG_KSU) += kernelsu/\n" >> drivers/Makefile
python3 - <<'PYEOF'
p = "drivers/Kconfig"
s = open(p).read()
line = 'source "drivers/kernelsu/Kconfig"'
if line not in s:
    idx = s.rstrip().rfind("endmenu")
    assert idx > 0
    open(p, "w").write(s[:idx] + line + "\n" + s[idx:])
p = "drivers/kernelsu/Kbuild"
s = open(p).read()
if "-DKSU_VERSION=16" in s:
    open(p, "w").write(s.replace("-DKSU_VERSION=16", "-DKSU_VERSION=32767"))
p = "tools/lib/bpf/libbpf.c"
s = open(p).read()
old = "next_path = strchr(s, ':');"
if old in s:
    open(p, "w").write(s.replace(old, "next_path = (char *)strchr(s, ':');", 1))
print("[ksu-build] tree patches applied")
PYEOF
# WARNING: never extract this tarball onto NTFS/Windows paths: 13 file pairs
# differ only by case (xt_DSCP.c vs xt_dscp.c target/match, xt_RATEEST.c, uapi
# headers...) and silently overwrite each other on case-insensitive filesystems.
# Always extract on the WSL native fs (as this script does via $WORK).

export LLVM=1
cp "$KSU_PKG/kernel-ranchu.stock.config" .config
scripts/config --set-str LOCALVERSION "-android15-8-gb66429556fb8-ab13070261" \
               --disable LOCALVERSION_AUTO --enable KSU \
               --enable KSU_X86_PATCH_SYSCALL_DISPATCHER \
               --disable WERROR --disable KVM_WERROR
make olddefconfig < /dev/null > /dev/null 2>&1
REL=$(make -s kernelrelease 2>/dev/null)
echo "[ksu-build] kernelrelease=$REL"
if [ "$REL" != "$EXPECTED_RELEASE" ]; then
  echo "ERROR: kernelrelease mismatch (expected $EXPECTED_RELEASE)" >&2; exit 1
fi

echo "[ksu-build] building bzImage -j${KSU_JOBS:-$(nproc)} at $(date)"
make -j"${KSU_JOBS:-$(nproc)}" bzImage > "$WORK/build.log" 2>&1 || { tail -30 "$WORK/build.log"; exit 1; }

cp arch/x86/boot/bzImage "$OUT/kernel-ranchu-ksu"

echo "[ksu-build] modules: stock prebuilt .ko carry Android-clang18 modversions CRCs and are"
echo "[ksu-build] rejected by this kernel (module_layout mismatch) -> build our own:"
echo "[ksu-build] enable the emulator drivers the stock IKCONFIG leaves unset, build in-tree"
echo "[ksu-build] modules, plus goldfish_{pipe,sync,address_space} from kernel/common-modules"
echo "[ksu-build] virtual-device (android15-6.6 @211d96f8) as external modules."
for s in HW_RANDOM_VIRTIO VIRTIO_DMA_SHARED_BUFFER CFG80211 MAC80211 MAC80211_HWSIM \
         VIRT_WIFI BATTERY_GOLDFISH VIRTIO_INPUT VIRTIO_NET DMABUF_HEAPS_SYSTEM \
         SND_VIRTIO VIRTIO_PMEM; do
  scripts/config --module "$s"
done
make olddefconfig < /dev/null > /dev/null 2>&1
make -j"${KSU_JOBS:-$(nproc)}" modules >> "$WORK/build.log" 2>&1 || { tail -20 "$WORK/build.log"; exit 1; }
VD_TAR=$WORK/virtual-device.tar.gz
VD_SHA=211d96f861e1d6061ecb6bbe6e289ce8bf144290
BUNDLED_VD_TAR=${VIRTUAL_DEVICE_TAR:-$KSU_PKG/upstream/common-modules-virtual-device-$VD_SHA.tar.gz}
if [ -f "$BUNDLED_VD_TAR" ]; then
  cp -f "$BUNDLED_VD_TAR" "$VD_TAR"
elif [ ! -f "$VD_TAR" ]; then
  curl -sL -o "$VD_TAR" "https://android.googlesource.com/kernel/common-modules/virtual-device/+archive/$VD_SHA.tar.gz"
fi
if [ ! -d "$WORK/virtual-device/goldfish_drivers" ]; then
  mkdir -p "$WORK/virtual-device" && tar -xzf "$VD_TAR" -C "$WORK/virtual-device"
fi
mkdir -p "$WORK/gfext/uapi/goldfish"
cp "$WORK"/virtual-device/goldfish_drivers/{goldfish_pipe.c,goldfish_sync.c,goldfish_address_space.c,defconfig_test.h} "$WORK/gfext/"
cp "$WORK"/virtual-device/uapi/goldfish/*.h "$WORK/gfext/uapi/goldfish/"
printf 'ccflags-y += -I$(src)/uapi -I$(src)\nobj-m += goldfish_pipe.o\nobj-m += goldfish_sync.o\nobj-m += goldfish_address_space.o\n' > "$WORK/gfext/Kbuild"
make -C "$KT" M="$WORK/gfext" modules >> "$WORK/build.log" 2>&1 || { tail -20 "$WORK/build.log"; exit 1; }
mkdir -p modules-out
find . "$WORK/gfext" -name '*.ko' -exec cp {} modules-out/ \; 2>/dev/null || true
ls modules-out | wc -l
cp -r modules-out "$OUT/ksu-modules" 2>/dev/null || true
sha256sum arch/x86/boot/bzImage | sed "s|arch/x86/boot/bzImage|kernel-ranchu-ksu|" > "$OUT/kernel-ranchu-ksu.sha256"
{
  echo "kernel/common commit: $SRC_COMMIT (android15-6.6, SUBLEVEL=66)"
  echo "kernelrelease: $REL"
  echo "KernelSU: v3.3.2 (32767), built-in CONFIG_KSU=y, X86_PATCH_SYSCALL_DISPATCHER=y"
  echo "config base: kernel-ranchu.stock.config (IKCONFIG extracted from stock kernel-ranchu)"
  echo "patches: drivers/kernelsu integration; Kbuild KSU_VERSION 16->32767; libbpf const cast; WERROR/KVM_WERROR off"
  echo "toolchain: $(clang --version | head -1) / $(ld.lld --version | head -1) / host gcc $(gcc --version | head -1)"
  echo "artifact: $(sha256sum "$OUT/kernel-ranchu-ksu")"
  echo "built: $(date -Is)"
} > "$OUT/kernel-build-record.txt"
cat "$OUT/kernel-build-record.txt"
echo "[ksu-build] DONE"
