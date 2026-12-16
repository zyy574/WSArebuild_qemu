#!/bin/bash
# R158 follow-up: build kernel-ranchu-ksu-arm64 (AOSP kernel/common android15-6.6
# + KernelSU v3.3.2 built-in), adapted from branches\ksu-common TK-0 recipe.
# Runs inside WSL Ubuntu. Config base = IKCONFIG extracted from stock
# google_apis arm64 kernel-ranchu. LOCALVERSION spoofs the stock release
# string so our rebuilt modules' vermagic matches stock expectations.
set -eu
REPO36=/mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36
KSU_REPO=/mnt/f/WorkBuddy/WSArebuild/output/p0/branches/ksu-common
WORK=${KSU_BUILD_DIR:-$HOME/tk0build-arm64}
KT=$WORK/kernel-common
EXPECTED_RELEASE=6.6.66-android15-8-gd0c43a640eab-ab13812146-4k
mkdir -p "$WORK"
cd "$WORK"

pick_tarball() {
  if [ ! -f arm64-stock.tar.gz ]; then
    echo "[ksu-arm64] downloading kernel/common @ d0c43a640eab (stock arm64 commit)" >&2
    curl -sL -o arm64-stock.tar.gz "https://android.googlesource.com/kernel/common/+archive/d0c43a640eab.tar.gz" || true
  fi
  if tar -tzf arm64-stock.tar.gz >/dev/null 2>&1 && tar -tzf arm64-stock.tar.gz | grep -qx "Makefile"; then
    echo "[ksu-arm64] using exact stock commit tarball" >&2
    echo arm64-stock.tar.gz
  elif [ -f "$HOME/tk0build/kernel-common.tar.gz" ]; then
    echo "[ksu-arm64] stock tarball unusable; falling back to TK-0 cached b66429556fb8 tarball (LOCALVERSION spoof)" >&2
    echo "$HOME/tk0build/kernel-common.tar.gz"
  else
    echo "[ksu-arm64] downloading b66429556fb8 tarball" >&2
    curl -sL -o arm64-stock.tar.gz "https://android.googlesource.com/kernel/common/+archive/b66429556fb8.tar.gz"
    echo arm64-stock.tar.gz
  fi
}
TAR=$(pick_tarball)
case "$TAR" in /*) ;; *) TAR=$WORK/$TAR ;; esac
echo "[ksu-arm64] tarball: $TAR"
if [ ! -d "$KT/drivers" ]; then
  rm -rf "$KT"
  mkdir -p "$KT"
  tar -xzf "$TAR" -C "$KT"
  test -d "$KT/drivers" || { echo "[ksu-arm64] ERROR: extraction produced no drivers/ at $KT" >&2; exit 1; }
fi
cd "$KT"

echo "[ksu-arm64] integrating KernelSU v3.3.2"
KS_SRC=$KSU_REPO/src/KernelSU-3.3.2/kernel
test -d "$KS_SRC"
if [ ! -e drivers/kernelsu ]; then cp -r "$KS_SRC" drivers/kernelsu; rm -rf drivers/kernelsu/.vscode; fi
rm -rf drivers/kernelsu/include/uapi
cp -r "$KSU_REPO/src/KernelSU-3.3.2/uapi" drivers/kernelsu/include/uapi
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
print("[ksu-arm64] tree patches applied")
PYEOF

export ARCH=arm64
export CROSS_COMPILE=aarch64-linux-gnu-
export LLVM=1
if [ ! -f "$REPO36/kernel-arm64.stock.config" ]; then
  scripts/extract-ikconfig "$REPO36/img36/kernel-ranchu" > "$REPO36/kernel-arm64.stock.config"
  echo "[ksu-arm64] IKCONFIG extracted: $(wc -l < "$REPO36/kernel-arm64.stock.config") lines"
fi
cp "$REPO36/kernel-arm64.stock.config" .config
scripts/config --set-str LOCALVERSION "-android15-8-gd0c43a640eab-ab13812146-4k" \
               --disable LOCALVERSION_AUTO --enable KSU \
               --disable TRIM_UNUSED_KSYMS \
               --disable WERROR --disable KVM_WERROR
make olddefconfig < /dev/null > /dev/null 2>&1
REL=$(make -s kernelrelease 2>/dev/null)
echo "[ksu-arm64] kernelrelease=$REL"
if [ "$REL" != "$EXPECTED_RELEASE" ]; then
  echo "ERROR: kernelrelease mismatch (expected $EXPECTED_RELEASE)" >&2; exit 1
fi
grep -E "^CONFIG_KSU=|^CONFIG_LOCALVERSION=" .config || true

echo "[ksu-arm64] building Image -j${KSU_JOBS:-$(nproc)} at $(date)"
make -j"${KSU_JOBS:-$(nproc)}" Image > "$WORK/build.log" 2>&1 || { tail -40 "$WORK/build.log"; exit 1; }
cp arch/arm64/boot/Image "$REPO36/kernel-ranchu-ksu-arm64"

echo "[ksu-arm64] building modules"
for s in HW_RANDOM_VIRTIO VIRTIO_DMA_SHARED_BUFFER CFG80211 MAC80211 MAC80211_HWSIM \
         VIRT_WIFI BATTERY_GOLDFISH VIRTIO_INPUT VIRTIO_NET DMABUF_HEAPS_SYSTEM \
         SND_VIRTIO VIRTIO_PMEM; do
  scripts/config --module "$s"
done
make olddefconfig < /dev/null > /dev/null 2>&1
make -j"${KSU_JOBS:-$(nproc)}" modules >> "$WORK/build.log" 2>&1 || { tail -30 "$WORK/build.log"; exit 1; }
VD_TAR=$WORK/virtual-device.tar.gz
VD_SHA=211d96f861e1d6061ecb6bbe6e289ce8bf144290
if [ ! -f "$VD_TAR" ]; then
  if [ -f "$HOME/tk0build/virtual-device.tar.gz" ]; then cp "$HOME/tk0build/virtual-device.tar.gz" "$VD_TAR";
  else curl -sL -o "$VD_TAR" "https://android.googlesource.com/kernel/common-modules/virtual-device/+archive/$VD_SHA.tar.gz"; fi
fi
if [ ! -d "$WORK/virtual-device/goldfish_drivers" ]; then
  mkdir -p "$WORK/virtual-device" && tar -xzf "$VD_TAR" -C "$WORK/virtual-device"
fi
mkdir -p "$WORK/gfext/uapi/goldfish"
cp "$WORK"/virtual-device/goldfish_drivers/{goldfish_pipe.c,goldfish_sync.c,goldfish_address_space.c,defconfig_test.h} "$WORK/gfext/"
cp "$WORK"/virtual-device/uapi/goldfish/*.h "$WORK/gfext/uapi/goldfish/"
printf 'ccflags-y += -I$(src)/uapi -I$(src)\nobj-m += goldfish_pipe.o\nobj-m += goldfish_sync.o\nobj-m += goldfish_address_space.o\n' > "$WORK/gfext/Kbuild"
make -C "$KT" M="$WORK/gfext" modules >> "$WORK/build.log" 2>&1 || { tail -30 "$WORK/build.log"; exit 1; }
rm -rf "$REPO36/modules-out-arm64"
mkdir -p "$REPO36/modules-out-arm64"
find . "$WORK/gfext" -name '*.ko' -exec cp {} "$REPO36/modules-out-arm64/" \; 2>/dev/null || true
echo "[ksu-arm64] modules-out count: $(ls "$REPO36/modules-out-arm64" | wc -l)"
sha256sum "$REPO36/kernel-ranchu-ksu-arm64"
{
  echo "kernel/common: stock commit d0c43a640eab attempt, fallback b66429556fb8 (see build.log head)"
  echo "kernelrelease: $REL"
  echo "KernelSU: v3.3.2 (32767), built-in CONFIG_KSU=y (arm64, no x86 dispatcher)"
  echo "config base: kernel-arm64.stock.config (IKCONFIG from stock arm64 kernel-ranchu)"
  echo "toolchain: $(clang --version | head -1) / $(aarch64-linux-gnu-gcc --version | head -1)"
  echo "artifact sha256: $(sha256sum "$REPO36/kernel-ranchu-ksu-arm64" | cut -d' ' -f1)"
  echo "built: $(date -Is)"
} > "$REPO36/kernel-arm64-build-record.txt"
cat "$REPO36/kernel-arm64-build-record.txt"
echo "[ksu-arm64] DONE"
