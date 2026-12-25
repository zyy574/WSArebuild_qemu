# WSArebuild — Android on Windows

WSArebuild is an open-source Android-on-Windows runtime environment built on QEMU. It supports **x64 (WHPX)** and **Windows on ARM (WoA ARM64)**, offers a desktop-like experience for windows, input, graphics acceleration, and memory reclamation, and includes KernelSU.

The project is currently in **usable beta stage**: the core startup, graphics, windowing, input, and idle-pause paths are working, with ongoing work focused on compatibility, performance, and release experience.

## Key Advantages

- **Better hybrid CPU scheduling**: Windows P-cores and E-cores are mapped correctly to Android, so foreground apps prefer big cores and background work stays on little cores. The manager lets you adjust the number of P-cores and E-cores; the default is 4 big + 4 little cores (or fewer little cores if the host has fewer), avoiding foreground apps being scheduled onto little cores by mistake.
- **Near-zero resource use when idle, fast to return**: when no window is visible for a while (90 seconds by default), the instance automatically reclaims memory and pauses. Measured Task Manager working sets: the manager itself uses about **56 MB (x64) / 68 MB (ARM at 200% scaling)**, and the QEMU instance itself drops to about **2 MB (1.6–1.8 MB)** after being paused and trimmed, with CPU essentially at 0. Reopening an app restores the display in about 1–5 seconds. zram defaults to 100% of the guest's maximum memory and can be adjusted in the manager up to 150%.
- **High-refresh display with direct GPU access**: supports 120 Hz presentation, with app frames going through gfxstream directly to the host GPU (zero-copy); WGL → GLES and Vulkan acceleration are both in place. NVIDIA and AMD GPUs have both been tested and work correctly; Intel integrated graphics acceleration has not yet been tested.
- **Desktop-style app windows**: up to 3 independent app windows can be open at once, with drag, resize, minimize, and close support. You can type Chinese directly into Android apps using the Windows input method, without installing an Android IME in the guest.
- **No dependency on system apps**: freeform windows, direct IME input, and similar features do not depend on specific system apps or vendor ROMs; in theory, any GSI can gain these capabilities through adaptation.
- **In-app links open in the Windows browser**: `http/https` VIEW intents are handed to the desktop browser through the `com.p0.hostbrowser` companion component (only VIEW intents are intercepted; WebView-internal navigation does not go through it). The manager provides a master passthrough switch, component status, recheck, install/update, and set/clear default browser actions. The x64 seed image preinstalls the component and the default BROWSER role; ARM64 has not yet been verified on real hardware.
- **Host Downloads and guest `/sdcard/Download` are the same directory**: by default the Windows Downloads folder and the guest `/sdcard/Download` are exposed as one directory with real-time bidirectional access and MediaStore indexing (mounted at `/data/media/0/Download` by the root-side user-space FUSE daemon `p0fsd`, with no QEMU or image changes). The manager can additionally enable Documents/Pictures/Music/Videos and one custom shared folder (off by default, SAF only); deletions go to the Windows Recycle Bin by default. Same-directory mounting requires root (KernelSU is integrated in the x64/ARM64 mainline kernels).
- **Windows on ARM support**: native ARM64 builds run on WoA devices such as Snapdragon 8cx Gen 3; startup, 120 Hz presentation, input, and memory reclamation have been verified. Vulkan acceleration on WoA has not yet been tested.
- **Built-in KernelSU**: both x64 and ARM64 kernels integrate KernelSU, so root access is available without flashing anything extra.

## Feature Status Matrix

Legend: ✅ Implemented and tested　◐ Implemented, partial path verified　Not tested　Planned　— Not applicable

| Platform / GPU | Hybrid CPU mapping | Idle reclaim & pause | 120 Hz presentation | WGL → GLES | Vulkan acceleration | Zero-copy GPU | Freeform windows (≤3) | Direct IME input | KernelSU | WoA support | Fast adaptation for any GSI (planned) | Open in Windows browser | File system sharing | GLES/Vulkan improvements (planned) |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| x64 + NVIDIA | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — | Planned | ✅ | ✅ (same-dir mount) | Planned |
| x64 + AMD | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — | Planned | ✅ | ✅ (same-dir mount) | Planned |
| x64 + Intel | ✅ | ✅ | ✅ | Not tested | Not tested | Not tested | ✅ | ✅ | ✅ | — | Planned | ✅ | ✅ (same-dir mount) | Planned |
| ARM64 + 8cx Gen 3 | ✅ | ✅ | ✅ | ✅ | Not tested | ✅ (GL path) | ✅ | ✅ | ✅ | ✅ (Vulkan not tested) | Planned | Not tested | Not tested | Planned |

Notes:

- x64 NVIDIA and AMD have both been tested; AMD results are basically consistent with NVIDIA.
- Intel integrated graphics have not yet been separately tested for WGL → GLES, Vulkan, or the zero-copy GPU path; shared x64 capabilities (including Windows-browser passthrough and file sharing) are provided by the same x64 mainline.
- ARM64 8cx Gen 3 supports the GL zero-copy path and 120 Hz presentation; Vulkan acceleration has not yet been tested. Browser passthrough and file sharing have not yet been verified on ARM64 hardware.
- Browser passthrough: `http/https` VIEW intents are routed through the default browser role to `com.p0.hostbrowser`, which bridges to p0mgr on port 17006 (falling back to subsequent ports if occupied) and asks Windows to open the URL in the default browser; the activity then finishes immediately. The manager provides a master switch, component status, recheck, install/update, and set/clear default browser actions. If the host is unreachable or times out (~1.5 s), it falls back to another guest browser if available, otherwise shows a Toast; `P0MGR_BROWSER=0` temporarily disables passthrough. The x64 seed image preinstalls the component and BROWSER role; ARM64 has not yet been verified on real hardware. Only VIEW intents are intercepted, WebView-internal navigation does not go through it, and OAuth/Custom Tabs return flows are not covered.
- File system sharing: by default only the host Downloads folder and the guest `/sdcard/Download` become the same directory (real-time bidirectional access, MediaStore-indexed), composed of the p0mgr host file service (127.0.0.1:17007), the SAF provider `com.p0.hostfiles`, and the root-side FUSE daemon `p0fsd` (mounted at `/data/media/0/Download`). Additional presets (Documents/Pictures/Music/Videos) and one custom folder can be enabled in the manager (off by default, SAF only); deletions go to the Windows Recycle Bin by default, and writes to read-only roots are rejected on the host side. Root is required (KernelSU is integrated in the mainline kernel); there is no mirror-sync fallback for non-root environments (p0fsd does not run, leaving only SAF). Verified on x64 hardware (same-directory mount, bidirectional read/write, MediaStore scan, unmount on exit); not yet tested on ARM64.
- Planned features have not been implemented yet: fast adaptation for any GSI, and further GLES optimization plus broader Vulkan coverage.

## Quick Start

1. Download the release package for your architecture from Releases (`WSArebuild-V0.5.1-x64.zip` or `WSArebuild-V0.5.1-arm64.zip`).
2. Extract the whole archive to a **writable** directory (for example `D:\WSArebuild`; do not use a read-only location).
3. Run `WSArebuildSetup.exe` (or `install.cmd`) from the extracted root. The setup program will:
   - check Windows Hypervisor Platform / WHPX, WGL (OpenGL), and Vulkan;
   - write default settings for this machine (memory: half of RAM when ≤16 GB, 8 GB when >16 GB; CPU: number of P-cores, capped at 6);
   - expand `run\ud-userdata.qcow2` on first run (64 GB sparse qcow2; existing data is not overwritten), with an install progress bar and completion prompt;
   - create the manager shortcut `WSArebuild管理器.lnk` in the extracted root;
   - optionally register per-user logon auto-start and an uninstall entry.
   - On WoA devices without WGL, install the “OpenCL and OpenGL Compatibility Pack” first.
4. Double-click `WSArebuild管理器.lnk` in the root to start the manager (equivalent to running `p0mgr\bin\<arch>\p0mgr.exe`), then launch apps from the manager.
5. Uninstall: run `uninstall.cmd` (or `WSArebuildSetup.exe --uninstall`) from the root. This removes the auto-start / uninstall registry entries and asks whether to delete generated data.

PowerShell and Python are not required at runtime.

The release package `tools\` directory ships `hostbrowser.apk`, `hostfiles.apk`, and `p0fsd-x64` / `p0fsd-arm64`: browser passthrough and the default Downloads same-directory share are provisioned automatically on first attach (component install/configuration/mount); other shared folders can be enabled as needed in the manager's “File sharing” options (root required).

> This repository primarily contains source code and build scripts. It does not include compiled binaries, system images, official Android Emulator binaries, or toolchains. See “Not Included” for details.

---

## 1. Directory Layout

```text
WSArebuild/
├── README.md                        Chinese README
├── README.en.md                     This file
├── LICENSES/                        Third-party license texts and index
├── patches/                         Diffs and changed-file lists relative to upstream
│   ├── qemu-changes-vs-upstream.patch
│   ├── gfxstream-changes-vs-upstream.patch
│   ├── qemu-status-files.txt
│   └── gfxstream-status-files.txt
├── host/
│   ├── qemu/                        Complete QEMU 11 branch source (MSVC port + P0 device/rendering/input/window adaptations)
│   ├── gfxstream/                   Complete gfxstream branch source (WGL/Windows backend, multi-display changes, etc.)
│   ├── p0mgr/                       Host manager source (C++20 + Dear ImGui 1.91.8)
│   ├── amhelper/                    AmHelper.java (guest agent, compiled to p0am.dex)
│   ├── hostime/                     HostIME / P0CatalogServer Android app source
│   ├── hostbrowser/                 HostBrowser (com.p0.hostbrowser) Android app source
│   ├── hostfiles/                   HostFiles (com.p0.hostfiles) SAF DocumentsProvider source
│   ├── p0fsd/                       Guest-side user-space FUSE daemon for same-directory sharing (no-libc C, x64/arm64)
│   └── scripts/
│       ├── mainline/                x64 mainline launch/debug scripts (launch/run/fhci/wifi-prep/net-boot/setdpi)
│       ├── build/                   QEMU build script (build_msvc.ps1), msvc-shim, patches, DPI manifest, T3-lite scripts
│       ├── deps/                    Third-party dependency build scripts, CMake ports, cross-compilation files, reports
│       └── arm64/                   ARM64 mainline launch scripts and release packaging notes
├── guest/
│   ├── gsi-x64/                     x64 GSI branch build scripts (patch vendor / initrd / userdata)
│   ├── kernel-x64/                  x64 KernelSU kernel build scripts, config, build records, KernelSU v3.3.2 source
│   └── arm64/                       ARM64 guest image/kernel build scripts, config, verification tools
└── third_party/
    ├── aemu/                        aemu (Android emulator host-common, emu-36-1-release)
    ├── abseil/                      abseil-cpp source required for headers/libraries
    └── deps/                        glib / pixman / libffi and other dependency source archives plus SOURCES.md
```

## 2. Components and Upstream Baselines

| Component | Repository path | Upstream baseline | Notes |
| --- | --- | --- | --- |
| QEMU | `host/qemu/` | QEMU 11.1.90, commit `df41f099cdd016a026b85308fd9cb50a06aba7d4` (gitlab.com/qemu-project/qemu) | MSVC/clang-cl port; adds `hw/misc/p0_*`, `hw/net/virtio-wifi.c`, `goldfish_*` devices, `include/msvc-posix.h`, WHPX ARM64/multi-display/input/freeze-mask changes, and modifications across `hw/display`, `hw/input`, `ui/`, `target/*/whpx`, etc. |
| gfxstream | `host/gfxstream/` | `0eb17af5d0216fce174aa63abe6098367931a20f` (github.com/google/gfxstream) | Windows WGL backend, multi-display paint jobs, captured bitmaps, presentation signature export, etc.; roughly 39 modified files |
| p0mgr | `host/p0mgr/` | Project-owned | Win32/D3D11 manager; bundles third-party Dear ImGui 1.91.8 (MIT) |
| AmHelper | `host/amhelper/` | Project-owned | `AmHelper.java`, run by `app_process` with shell identity |
| HostIME | `host/hostime/` | Project-owned | `P0HostIme`, `P0CatalogServer/Service`, and related Android source and build scripts |
| HostBrowser | `host/hostbrowser/` | Project-owned | Browser passthrough guest component (`com.p0.hostbrowser`, dex-only) |
| HostFiles | `host/hostfiles/` | Project-owned | File-sharing SAF DocumentsProvider (`com.p0.hostfiles`, dex-only; talks to the host FileService on port 17007) |
| p0fsd | `host/p0fsd/` | Project-owned | No-libc freestanding C, raw FUSE + 17007 RPC; root in the guest mounts a host share at `/data/media/0/<Dir>` |
| KernelSU | `guest/kernel-x64/src/KernelSU-3.3.2/` | KernelSU v3.3.2 | Kernel integration source; kernel patches/configuration are in `guest/kernel-x64/` |
| aemu | `third_party/aemu/` | `7e11d40d0aa8ee3cfa8012c5eeaee01e1e765ccd` (emu-36-1-release) | T3-lite builds static libraries such as `aemu-host-common.lib` |
| abseil | `third_party/abseil/` | `000dabbd0c985dae5c40eb3a9531d4c8ee3f9d18` | Headers and libraries required to build QEMU/gfxstream |
| Third-party dependency sources | `third_party/deps/` | glib 2.88.0, pixman 0.46.4, libffi 3.5.2, pcre2 10.46, zlib 1.3.1, libpng 1.6.44, lz4 1.10.0, libxml2 2.9.2 | See `SOURCES.md` in that directory |
| Kernel upstream | Not included (downloaded by scripts) | x64: kernel/common `b66429556fb8` (android15-6.6); arm64: kernel/common `d0c43a640eab` | Build scripts download from android.googlesource.com and apply patches |
| GSI / system images | Not included | x64: AOSP API 36 `default/x86_64`; arm64: `google_apis;arm64-v8a` API 36 r07 | Scripts modify vendor/initrd/userdata |

`patches/` contains diffs relative to upstream (excluding files that upstream represents as symlinks, to avoid Windows newline/symlink diff failures) along with complete lists of modified and added files for code review.

## 3. Build Environment

| Tool | Version / reference environment | Purpose |
| --- | --- | --- |
| Visual Studio | VS 2022/2026 Community, MSVC v14.51, Windows SDK 10.0.26100.0 | MSVC runtime, `rc.exe`, `mt.exe` |
| LLVM/clang-cl | LLVM 23.1.6 (`llvm-msvc/`; the x86_64 version is used for both x64 and arm64 cross-compilation) | Builds gfxstream / aemu / QEMU |
| CMake + Ninja | Bundled with VS (CMake 4.2.x / Ninja 1.13.x) | gfxstream, aemu, third-party dependencies |
| Python | 3.13 + meson 1.12.1 + pkgconf 3.0.11 | QEMU configure / meson, dependency builds |
| Git for Windows | Its `usr/bin` is required (bash, sed, etc.) | QEMU configure |
| WSL2 Ubuntu | Ubuntu clang 21 / LLD 21 / gcc 15 | Builds the Android kernel |
| JDK 8 + JRE 17 + Android build-tools 30 + platform-34 `android.jar` | Build tools directory | Builds `hostime.apk`, `hostbrowser.apk`, `hostfiles.apk`, and `p0am.dex` |
| Official Android Emulator 36.1/37.4.2 packages | Official emulator directory | Provide runtime DLLs and import libraries |

The build paths below use a reference directory layout; adjust path parameters in the scripts for your local environment.

### Build Order

1. **Third-party dependency sysroot**: extract `third_party/deps/*.tar.*` into the dependency source directory and run `host/scripts/deps/build_deps.ps1` (x64) or `build_deps_arm64.ps1` (arm64) to produce the sysroot for glib, pixman, libffi, pcre2, zlib, libpng, lz4, and libxml2.
2. **aemu static libraries**: run `host/scripts/build/build_t3lite.ps1` to produce `aemu-host-common.lib`, `aemu-base.lib`, `logging-base.lib`, etc.
3. **gfxstream**: build `host/gfxstream` with clang-cl, Ninja, and CMake using `BUILD_STANDALONE=ON` and `CMAKE_BUILD_TYPE=Release`; for arm64, set `CMAKE_SYSTEM_PROCESSOR=ARM64` for cross-compilation. Outputs include `gfxstream_backend.dll` and static libraries.
4. **QEMU**: copy `host/qemu/` into the build directory, review and adjust the dependency paths and import library paths in `host/scripts/build/build_msvc.ps1`, then run `build_msvc.ps1` (use `-Arch arm64` for ARM64). **Every rebuild of the executable must be followed by running `host/scripts/mainline/setdpi.ps1`** to inject the PerMonitorV2 DPI manifest; otherwise window sizing and scaling will be incorrect.
5. **p0mgr**: run `build.ps1` in `host/p0mgr/` (builds both x64 and arm64 by default; outputs go to `bin/`).
6. **AmHelper**: run `build-amhelper.ps1` in `host/amhelper/` to produce `p0am.dex`.
7. **HostIME**: run `build-hostime.ps1` in `host/hostime/` to produce `hostime.apk`.
8. **HostBrowser**: run `build-hostbrowser.ps1` in `host/hostbrowser/` to produce `hostbrowser.apk` (dex-only, architecture-independent). Place the APK under `tools/` (the release root or a discoverable parent `tools/`); on attach p0mgr checks the component and default BROWSER role and fills them in when the master switch is on (it does not auto-install when the APK is missing; the x64 seed image already preinstalls the component and BROWSER role; to preinstall in a seed manually, run `pm install` and `cmd role add-role-holder --user 0 android.app.role.BROWSER com.p0.hostbrowser`).
9. **HostFiles / p0fsd**: run `build-hostfiles.ps1` in `host/hostfiles/` to produce `hostfiles.apk`; run `build.ps1` in `host/p0fsd/` to produce `p0fsd-x64` / `p0fsd-arm64` and copy them to `host/p0mgr/bin/<arch>/` (or cross-compile manually with VS LLVM clang + ld.lld). Place `hostfiles.apk` and `p0fsd-*` where p0mgr can discover them (`tools/` in the release root or a parent `tools/` beside the manager); on attach p0mgr installs the APK, writes `share.json`, grants `MANAGE_EXTERNAL_STORAGE`, pushes p0fsd, and mounts same-directory shares only for enabled presets (Downloads by default; root required; no seed preinstall needed).
10. **Guest images**: for x64, use the scripts in `guest/gsi-x64/` and `guest/kernel-x64/` to generate the GSI, kernel, and initrd/vendor; for arm64, use `guest/arm64/build-ksu-kernel-arm64.sh`, `make-vendor-raw36.sh`, `make-gsi-userdata36.sh`, etc.
11. **Run**: place the QEMU executable, `libgfxstream_backend.dll`, official emulator dependencies, BIOS, images, and initrd/vendor according to your actual layout, then run `p0mgr.exe` or use `host/scripts/mainline/launch-36-s3f.ps1`.

## 4. Not Included

The following items are not source code and must be obtained or built separately through their respective channels:

- **Build outputs**: `qemu-system-x86_64.exe` / `qemu-system-aarch64.exe`, `libgfxstream_backend.dll`, `p0mgr.exe`, `p0am.dex`, `hostime.apk`, `hostbrowser.apk`, `hostfiles.apk`, `p0fsd-x64` / `p0fsd-arm64`, `KernelSU.apk`, `ksud`, guest kernels, and images (`system.img`, `vendor*.img`, `initrd*`, `userdata`, `metadata`, `ramdisk`, etc.).
- **Official Android Emulator binaries**: official emulator runtime DLLs (such as `libandroid-emu-*.dll`, `libabseil_dll.dll`, `liblibprotobuf.dll`, ANGLE/SwiftShader, etc.). Download the official Android Emulator separately and comply with its license and NOTICE terms.
- **System image downloads**: the x64 mainline uses the AOSP API 36 `default/x86_64` image; the arm64 branch uses the `google_apis;arm64-v8a` API 36 r07 image, which contains proprietary Google components and **may not be redistributed**. It must be obtained from the Android SDK by the user.
- **Linux kernel source**: downloaded by build scripts from `android.googlesource.com/kernel/common` at the specified commits; this repository contains only configuration, patch logic, and build scripts.
- **Toolchains and SDKs**: Visual Studio / MSVC, Windows SDK, LLVM, Python, JDK, Android SDK/build-tools, WSL toolchain, etc.

## 5. Licenses and Compliance

| Component | License | Main obligations |
| --- | --- | --- |
| QEMU 11 (overall) | **GPL-2.0** (overall); some files are BSD/MIT/LGPL or GPL-2.0-or-later, see `LICENSES/QEMU-LICENSE-NOTICE.txt` | When distributing binaries, provide the complete corresponding source and build scripts; derivative works must be released under a GPLv2-compatible license; no additional restrictions may be imposed |
| libslirp (QEMU `subprojects/slirp`) | BSD-3-Clause | Retain copyright notices, conditions, and disclaimers |
| gfxstream | **Apache-2.0** | Retain LICENSE/NOTICE; mark modified files; distribute derivative works under Apache-2.0 |
| aemu, abseil, FlatBuffers (portions bundled with QEMU headers) | Apache-2.0 | Same as above; retain notices |
| Dear ImGui (bundled in p0mgr) | MIT | Retain copyright and license notices |
| KernelSU | `kernel/` and `uapi/` are **GPL-2.0-only**; other directories are **GPL-3.0-or-later** | Provide corresponding source when distributing binaries and comply with each license |
| Linux kernel (AOSP common) | GPL-2.0-only | When distributing kernel binaries, provide corresponding source, `.config`, patches, and build scripts |
| AOSP GSI / system components | Mostly Apache-2.0, with various other open-source licenses | Retain AOSP NOTICE and license texts; do not use proprietary Google apps |
| glib 2.88 | LGPL-2.1-or-later | Retain notices; when statically linked into the QEMU executable, ensure users can relink (provide object files/static libraries plus source, or switch to a shared library) |
| pixman / libffi / libxml2 / libpng / lz4 / pcre2 / zlib | MIT / BSD / BSD-like / zlib and other permissive licenses | Retain their respective copyright and license notices |
| Official Android Emulator DLLs (if distributed with packages) | Apache-2.0 + third-party NOTICE | Include `LICENSES/Android-Emulator-LICENSE.txt`, `Android-Emulator-NOTICE.txt` / `.csv` with the package |
| MSVC runtime, JDK, LLVM, Android SDK, and other tools | Microsoft / GPLv2+CE / Apache-2.0-with-LLVM-exception, etc. | External tools or runtimes; use and distribute under their respective licenses; not part of this project's source code |