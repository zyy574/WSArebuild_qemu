# R158_M4-latest-arm64 - mainline (2026-12-16) ported to Windows on ARM64

## What this is
The latest x64 mainline host stack cross-built for ARM64 and packaged to run
natively on Snapdragon 8cx Gen 3 (WoA):

- `bin\qemu-system-aarch64.exe` - QEMU 11 from current `qemu-src-msvc`
  (pool=4 multi-display, freeze-mask, loading window, reveal content gate,
  wheel/keyboard bridges, touch flow-control bridge incl. the 2026-12-12
  timer-overflow/leak fix, mem-opt Windows RAM decommit/recommit path),
  PerMonitorV2 manifest injected.
- `bin\libgfxstream_backend.dll` (= `gfxstream_backend.dll`) - arm64 backend
  rebuilt from current `gfxstream-src` (multi-display paint task path,
  capture-bitmap exports, main-screen present-signature exports).
- `bin\x64tools\qemu-img.exe` (+ its x64 DLLs) - qemu-img used by the launcher
  to inspect/resize the sparse qcow2 userdata. It is the same x64 binary the
  x64 release ships and runs on Windows 11 ARM64 through x64 emulation.
- `p0mgr\bin\arm64\p0mgr.exe` - current manager (Dear ImGui + D3D11, both
  archs from same source) + `p0am.dex` (AmHelper guest agent dex, deployed by
  the manager at runtime). Includes `dataMaxGb` / `P0_DATA_MAX_GB`, scheduled
  `drop_caches`, and post-boot one-shot `/data` resize via `p0e2fs`.
- Guest: **AOSP GSI BP2A.250605.031.A3 arm64-v8a** (user/release-keys/
  debuggable=0, SDK36) as system (`images\system-gsi.img`), matching the x64
  mainline GSI migration (2026-12-16). Kernel = `images\kernel-ranchu-ksu-arm64`
  (kernel/common @d0c43a640eab + KernelSU v3.3.2 built-in). Vendor =
  `images\vendor-gsi36.img` (stock arm64 vendor fs + our signed modules +
  x64 TK-2 GSI patches: GSI fstab, ksu-gsi.rc with gsi_console/logcat/
  mark-refresh/lock_settings, /bin/su hardlink, uwb apex + permission xml
  removed, ro.uwb.supported=0). Ramdisk = `images\ramdisk-gsi36.img`
  (GSI fstab: vda system / vdb vendor / vdc data / vdd metadata).
  userdata is a single-file sparse qcow2 seed (`images\ud-seed.qcow2`, no
  backing chain, 1MiB clusters, virtual 8GiB, ext4 ~5.8GiB, with arm64
  `resize2fs` + loader/libs in `/data/local/tmp/p0e2fs`). At launch it is
  copied to `run\ud-userdata.qcow2`, grown to `P0_DATA_MAX_GB` (default 64,
  range 8..512) with qemu-img, and after boot p0mgr runs one-shot online
  `resize2fs` on the mounted `/data` device. `images\metadata-raw.img` is a
  matched pair with the seed. Stock API36 fallback images are not shipped;
  the GSI image set is the only boot set.

## Memory optimizations and sparse userdata (aligned with x64, 2026-12-17)
- mem-opt: arm64 QEMU carries the same Windows RAM decommit/recommit patches
  as x64; the arm64 manager supports scheduled `drop_caches`, `dataMaxGb`, and
  `P0_DATA_MAX_GB`. `virtio-balloon` / free-page-reporting is **disabled by
  default** (it regressed x64 cold boot); set `P0_BALLOON=1` to opt in.
  `vendor-gsi36.img` includes the signed arm64 `virtio_balloon.ko`.
- Sparse userdata scheme 1: `images\ud-seed.qcow2` is a single-file qcow2
  seed (no backing file, cluster 1MiB, virtual size 8GiB) generated from the
  clean userdata with `/data/local/tmp/p0e2fs` injected. Each launch reuses
  `run\ud-userdata.qcow2`; if missing it is copied from the seed, then
  `qemu-img resize` grows the virtual disk to `P0_DATA_MAX_GB` (GiB, default
  64, valid 8..512). The drive is attached with `format=qcow2,discard=unmap`.
  After `sys.boot_completed=1` the manager resolves the mounted `/data` block
  device from `/proc/mounts` and runs `resize2fs` online once. Seed/metadata
  are a matched pair; shrinking the cap is not automatic (delete
  `run\ud-userdata.qcow2` to reset at the new cap). Log line:
  `log\data-cap.txt` (`DATA cap_gb=... virtual_gb=... physical_mb=... path=...`).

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
- UWB: `/etc/permissions/android.hardware.uwb.xml` AND
  `/apex/com.android.hardware.uwb.apex` deleted from vendor (x64 TK-2 fix).
  Verified: no `uwb` in service list, `dumpsys uwb` = Can't find service.
- Keyguard: `ksu-gsi.rc` execs `cmd lock_settings set-disabled --user 0 true`
  at sys.boot_completed (plus p0-keyguard service in vendor).
  Verified: `cmd lock_settings get-disabled --user 0` = true. This is the
  x64 external-display fix (keyguard made external tasks isSleeping=true).
- GSI serial console: GSI plat policy lacks a ttyAMA0 label rule, so init
  was denied opening `/dev/ttyAMA0` and `gsi_console` failed; fixed by
  appending `/dev/ttyAMA0 u:object_r:console_device:s0` to vendor
  `etc/selinux/vendor_file_contexts` and `/dev/ttyAMA0 0660 system system`
  to vendor `etc/ueventd.rc` (in `vendor-gsi36.img`). Verified: serial
  `console:/ $` prompt, `su 0 id` => uid=0 context=u:r:ksu:s0.
- GSI adb: `adbd` is not started by default on GSI (no usb config), and
  hostfwd 15555 (`-netdev user,...,hostfwd=tcp:127.0.0.1:15555-10.0.2.16:5555`
  + `virtio-net-pci`) needs adbd up; validation runs serial-only (hostime +
  KernelSU.apk pulled over wifi nc from host, pm install via serial).
  `tools\arm-validate-gsi.ps1` is the serial-driven validator;
  `tools\arm-install-mgr.ps1` installs the KernelSU manager APK;
  `tools\guest-wifi-enable.sh` (x64 TK-2 script) brings up wlan0 + lock/display settings.
  Note: a single large `nc` pull truncates the tail (~0.7MB on 14.8MB) under
  slirp/GSI, so APK pulls are done in 1MB chunks (`tools\arm-serve-once.ps1`
  per chunk, `stat -c %s` verify, retry, then `cat`); both scripts do this.
  Shipped userdata already has hostime + KernelSU manager (me.weishu.kernelsu)
  installed and validated.

## ARM-specific fixes for manager cold boot (2026-12-16 follow-up, desktop-verified)
- p0mgr arm64 (2026-12-16 rebuild, `p0mgr\bin\arm64\p0mgr.exe`):
  `ColdBoot` now waits for the guest console prompt (`console:/ $`) on the
  serial stream before sending the first command (`SerialConsole::
  WaitForConsole`). GSI's `gsi_console` starts late (~18-27s guest time);
  writing serial bytes before it is up corrupts the tty input path so every
  later `getprop sys.boot_completed` times out even though the guest booted
  (verified: early-send probe gets no marker, wait-for-prompt gets marker).
  Log now shows `COLD serial console prompt seen=1` then
  `COLD boot_completed after ~39s`.
- Guest memory minimum 4096MB: the arm64 KernelSU guest kernel panics at
  ~22-31s with `-m 3072` (`pagetypeinfo_showfree_print+0xe8` Oops at
  `fffffffe00000000` on system_server startup); `-m 4096` boots cleanly.
  `api36\run-p0-lc2-36-arm64.ps1` clamps `P0_QEMU_MEM_MB` to >= 4096, and
  `p0mgr\bin\arm64\data\settings.json` ships `memMb:4096` (manager's x64
  default 3072 is overridden for ARM).
- Guest WiFi auto-enable: `vendor-gsi36.img` `ksu-gsi.rc` starts oneshot
  service `p0-wifi` (`/system/bin/sh -c "..."`, `seclabel u:r:ksu:s0 root`)
  at `sys.boot_completed=1`: settings + `cmd wifi set-wifi-enabled enabled`
  + `cmd wifi connect-network AndroidWifi open`. Needed for p0mgr AMHELPER
  dex pull / Agent link (`nc 10.0.2.2`); previously failed with `Network is
  unreachable`. Verified: `wlan0` UP 10.0.2.16, ping 10.0.2.2 OK, manager
  log `AMHELPER ready: PONG P0AM1 v3 uid=0`, `AGENT LIST ok apps=12`,
  `GUI_READY apps=12`, launching Clock gives `AMHELPER start ... disp=2
  ok=1`, `STATE ... Live disp=2`, `[p0-multi] reveal presented-content-ok`.

## Deliberate deviations from the x64 mainline (read before comparing)
1. No `-Bluetooth` device / no fhci: WoA has no usable python for fhci.py.
   Guest bluetooth is kept enabled in the image and turned off with
   `settings put global bluetooth_on 0` (persisted in userdata by the
   validation step) - the sanctioned API36 method (AGENTS.md supplement).
   Host fhci config on x64 is untouched.
2. Guest system is the AOSP GSI BP2A arm64-v8a build (equivalent to the x64
   mainline GSI BP2A, which is x86_64-only and cannot run under WHPX arm64)
   with the KernelSU-built-in arm64 kernel. Only the GSI + KernelSU image
   set is shipped (no stock API36 fallback).
3. Vendor HWC vsync constant is unpatched: the arm64 HWC binary contains no
   `6250000` literal (different codegen), so no blind byte patch was applied.
   External-display tick rate is measured after first boot; patch only with
   disassembly evidence if it shows 160Hz.
4. RAM default 4096MB in the run script (x64 mainline manager default 3072);
   override with `P0_QEMU_MEM_MB` / manager VM settings.

## How to run (on the ARM machine desktop, interactive session)
Manager (normal use):
  powershell -ExecutionPolicy Bypass -File .\p0mgr\bin\arm64\p0mgr.exe   (double-click works too)
  Then use the manager UI: Start instance / open apps. The manager resolves
  `..\..\api36\launch-36-s3f.ps1` relative to its exe (layout preserved).

Direct QEMU (no manager):
  powershell -ExecutionPolicy Bypass -File .\api36\launch-36-s3f.ps1

Headless SSH validation (GSI stack, serial-driven; run by dev host
2026-12-16: VERDICT=PASS, boot marker ~33s, su 0 uid=0 u:r:ksu:s0,
su -V 32767, lock_settings get-disabled=true, hostime installed and
default IME, uwb service absent, guest poweroff clean; rerun anytime):
  powershell -ExecutionPolicy Bypass -File .\tools\arm-validate-gsi.ps1
  (boots with P0_GFX_NO_WIN=1, drives the guest over the serial console
  7002, enables wlan0 via tools\guest-wifi-enable.sh, pulls APKs from the
  host 10.0.2.2 via nc, installs via pm, then guest poweroff)
KernelSU manager APK install (headless):
  powershell -ExecutionPolicy Bypass -File .\tools\arm-install-mgr.ps1
Note: secondary display windows cannot be created in SSH session 0
(CreateWindowEx err=1407 in gfx log) - window/manager visuals must be
checked in an interactive desktop run, which is the remaining manual step.

## Layout
  bin\                 qemu exe + backend DLLs + slirp + VC runtime + adb
  bin\x64tools\        qemu-img.exe + x64 DLLs (sparse userdata resize)
  share\qemu\          efi-virtio.rom (-L path)
  images\              system-gsi.img vendor-gsi36.img kernel-ranchu-ksu-arm64
                       ramdisk-gsi36.img ud-seed.qcow2 metadata-raw.img
  run\                 runtime ud-userdata.qcow2 (created from seed at launch)
  api36\               launch-36-s3f.ps1 (manager entry) + run script
  p0mgr\bin\arm64\     p0mgr.exe + p0am.dex (manager data\ created beside exe)
  tools\               hostime.apk ksud .allowlist guest-install-ksu.sh
                       arm-validate-ssh.ps1 arm-diag-serial.ps1 qmp-quit.ps1
  log\                 runtime logs (serial/vconsole/gfx-host/cmdline/data-cap)
  MANIFEST.txt         SHA256 + sizes of shipped files (regenerated at pack)

## Ports (all loopback)
serial 7002 (manager console), QMP 14466, adb vsock proxy 5561
(adb connect 127.0.0.1:5561), guest agent dials host 10.0.2.2:17001/17003/17004.

## Notes
- `images\ud-seed.qcow2` + `images\metadata-raw.img` are a matched pair
  (encryption keys in metadata). Never restore one without the other. The seed
  stays small on disk; `run\ud-userdata.qcow2` is created from it on first
  launch and grows sparsely with guest writes. Stop the instance via the
  manager / guest poweroff; a hard kill can corrupt /data (cache=unsafe).
  Delete `run\ud-userdata.qcow2` while stopped to reset data at the current
  `P0_DATA_MAX_GB`.
- smp default 4 + P0_VCPU_BIGBIND=1 (big-core soft bind). Do NOT raise to 8:
  homogeneous 8 vCPU oversubscription was measured disastrous (see handover).
