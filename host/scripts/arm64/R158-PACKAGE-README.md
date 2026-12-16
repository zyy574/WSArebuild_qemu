# R158_M4-latest-arm64 - mainline (2026-12-16) ported to Windows on ARM64

## What this is
The latest x64 mainline host stack cross-built for ARM64 and packaged to run
natively on Snapdragon 8cx Gen 3 (WoA):

- `bin\qemu-system-aarch64.exe` - QEMU 11 from current `qemu-src-msvc`
  (pool=4 multi-display, freeze-mask, loading window, reveal content gate,
  wheel/keyboard bridges, touch flow-control bridge incl. the 2026-12-12
  timer-overflow/leak fix), PerMonitorV2 manifest injected.
- `bin\libgfxstream_backend.dll` (= `gfxstream_backend.dll`) - arm64 backend
  rebuilt from current `gfxstream-src` (multi-display paint task path,
  capture-bitmap exports, main-screen present-signature exports).
- `p0mgr\bin\arm64\p0mgr.exe` - current manager (Dear ImGui + D3D11, both
  archs from same source; this copy is the 2026-12-16 arm64 build) +
  `p0am.dex` (AmHelper guest agent dex, deployed by the manager at runtime).
- Guest: official `google_apis;arm64-v8a` Android 16 (API36) images
  (`arm64-v8a-36_r07`), stock system/vendor/kernel. Ramdisk patched for the
  virt machine (see boot-chain notes below): second-stage fstab with
  metadata at `/dev/block/vdd`, bootconfig trailer with virt `boot_devices`.
  userdata+metadata are whole-disk ext4 images (userdata @07.0, metadata
  @08.0), first-boot encrypt-in-place. Shipped pair is post-first-boot:
  /data already encrypted, hostime installed, bluetooth_on=0 persisted.

## Boot-chain adaptations (API36-on-virt, found by serial diag 2026-12-16)
API36 init does not generate `/dev/block/platform/3f000000.pcie/...` mirror
links for PCI `boot_devices` (20s wait, ENOENT), and the stock metadata path
`a003c00.virtio_mmio` does not exist on virt at all. Working set:
- fstab metadata = `/dev/block/vdd` (whole-disk ext4 metadata image;
  GPT partition node `vdd1` hits an InitDevices uevent wait race - avoided).
- fstab vendor = `/dev/block/vdb` (whole-disk ext4 vendor image, stock
  partition fs + our modules; see KernelSU/UWB notes below).
- `boot_devices` only in the bootconfig trailer (space form); the comma
  cmdline form shadows it on API36 and must not be added.
- vdX enumeration is deterministic from PCI pins: vda=05.0 system,
  vdb=06.0 vendor, vdc=07.0 userdata, vdd=08.0 metadata (serial-confirmed).

## KernelSU / UWB / keyguard (aligned to x64 fixes, 2026-12-16 follow-up)
- Kernel: `kernel-ranchu-ksu-arm64` built from kernel/common @d0c43a640eab
  (exact stock commit) + KernelSU v3.3.2 built-in, config from stock IKCONFIG.
  `CONFIG_TRIM_UNUSED_KSYMS` disabled (abi_symbollist rule missing in tarball).
  Ramdisk/vendor modules are our builds, stripped THEN signed with the build
  key (arm64 GKI protected-export check rejects unsigned virtio_pci exports;
  kernel embeds the matching x509). ksud userspace is installed into /data/adb
  by tools\arm-validate-ssh.ps1 (TK-0 guest-install-ksu.sh method); the
  vendor p0-keyguard service re-marks shell tasks at every boot_completed.
  Verified: ksud supercall version 32767, `su 0 id` uid=0, INSTALL-KSU-DONE.
- UWB: `/etc/permissions/android.hardware.uwb.xml` deleted from vendor
  (x64 TK-2 fix). Verified: no `uwb` in service list, dumpsys uwb not found.
- Keyguard: vendor service `p0-keyguard` runs at sys.boot_completed:
  `cmd lock_settings set-disabled --user 0 true` (+ uwb disable + ksud mark).
  Verified: `cmd lock_settings get-disabled --user 0` = true. This is the
  x64 external-display fix (keyguard made external tasks isSleeping=true).

## Deliberate deviations from the x64 mainline (read before comparing)
1. No `-Bluetooth` device / no fhci: WoA has no usable python for fhci.py.
   Guest bluetooth is kept enabled in the image and turned off with
   `settings put global bluetooth_on 0` (persisted in userdata by the
   validation step) - the sanctioned API36 method (AGENTS.md supplement).
   Host fhci config on x64 is untouched.
2. Guest system is the stock emulator image (not the x64 GSI system), but
   the kernel IS KernelSU-built-in for arm64 (see KernelSU section) - the
   x64 GSI system image itself is x86_64-only and cannot run under WHPX arm64.
3. Vendor HWC vsync constant is unpatched: the arm64 HWC binary contains no
   `6250000` literal (different codegen), so no blind byte patch was applied.
   External-display tick rate is measured after first boot; patch only with
   disassembly evidence if it shows 160Hz.
4. RAM default 4096MB in the run script (x64 mainline manager default 3072);
   override with `P0_QEMU_MEM_MB` / manager VM settings.

## How to run (on the ARM machine desktop, interactive session)
Manager (normal use):
  powershell -ExecutionPolicy Bypass -File D:\NewWSA_test\R158_M4-latest-arm64\p0mgr\bin\arm64\p0mgr.exe   (double-click works too)
  Then use the manager UI: Start instance / open apps. The manager resolves
  `..\..\api36\launch-36-s3f.ps1` relative to its exe (layout preserved).

Direct QEMU (no manager):
  powershell -ExecutionPolicy Bypass -File D:\NewWSA_test\R158_M4-latest-arm64\api36\launch-36-s3f.ps1

Headless SSH validation (run by dev host 2026-12-16: VERDICT=PASS,
launcher Displayed 25s / BOOT_COMPLETED 30s host wall, hostime Success,
guest poweroff clean; rerun anytime):
  powershell -ExecutionPolicy Bypass -File D:\NewWSA_test\R158_M4-latest-arm64\tools\arm-validate-ssh.ps1
  (boots with P0_GFX_NO_WIN=1, checks BOOT_COMPLETED + launcher, applies
  bluetooth_on=0 + peak/min=120, installs tools\hostime.apk, guest poweroff)
Note: secondary display windows cannot be created in SSH session 0
(CreateWindowEx err=1407 in gfx log) - window/manager visuals must be
checked in an interactive desktop run, which is the remaining manual step.

## Layout
  bin\                 qemu exe + backend DLLs + slirp + VC runtime + adb
  share\qemu\          efi-virtio.rom (-L path)
  images\              system.img vendor-raw36.img kernel-ranchu-ksu-arm64
                       ramdisk-arm64.img userdata-raw.img metadata-raw.img
  api36\               launch-36-s3f.ps1 (manager entry) + run script
  p0mgr\bin\arm64\     p0mgr.exe + p0am.dex (manager data\ created beside exe)
  tools\               hostime.apk ksud .allowlist guest-install-ksu.sh
                       arm-validate-ssh.ps1 arm-diag-serial.ps1 qmp-quit.ps1
  log\                 runtime logs (serial/vconsole/gfx-host/cmdline)
  MANIFEST.txt         SHA256 + sizes of shipped files (regenerated at pack)

## Ports (all loopback)
serial 7002 (manager console), QMP 14466, adb vsock proxy 5561
(adb connect 127.0.0.1:5561), guest agent dials host 10.0.2.2:17001/17003/17004.

## Notes
- userdata-raw.img + metadata-raw.img are a matched pair (encryption keys in
  metadata). Never restore one without the other. Both are snapshot=off:
  guest writes persist (hostime, settings). Stop the instance via the
  manager / guest poweroff; a hard kill can corrupt /data (cache=unsafe).
- smp default 4 + P0_VCPU_BIGBIND=1 (big-core soft bind). Do NOT raise to 8:
  homogeneous 8 vCPU oversubscription was measured disastrous (see handover).
