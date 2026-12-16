# WSArebuild — Android on Windows Runtime Environment (Mainline Source Package)

This directory contains the complete source code for the current WSArebuild mainline, prepared for open-source publication. The mainline runs Android (API 36) on Windows:

- **Host virtual machine**: QEMU 11.1.90 (native MSVC / clang-cl build; x64 uses WHPX acceleration; includes a WoA ARM64 port)
- **Graphics backend**: gfxstream (Apache-2.0; custom-built `libgfxstream_backend.dll`, with multi-display and host Direct3D11/OpenGL presentation)
- **Host manager**: `p0mgr` (Win32 + Direct3D11 + Dear ImGui; launches instances and bridges windows, input, and peripherals)
- **Guest side**: AOSP API 36 GSI / images + KernelSU-integrated kernel (custom GSI for x64; stock emulator image with custom kernel for ARM64)
- **Guest agents**: `AmHelper` (`p0am.dex`, persistent shell-identity process) and `hostime.apk` (input method + catalog service)

> This package contains **source code and build scripts only**. It does not include compiled binaries, system images, official emulator binaries, or toolchains. See "Not Included".

---

## 1. Directory Layout

```
open-source/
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
│   └── scripts/
│       ├── mainline/                x64 mainline launch/debug scripts (launch/run/fhci/wifi-prep/net-boot/setdpi)
│       ├── build/                   QEMU build script (build_msvc.ps1), msvc-shim, patches, DPI manifest, T3-lite scripts
│       ├── deps/                    T2 third-party dependency build scripts, CMake ports, cross-compilation files, reports
│       └── arm64/                   ARM64 mainline launch scripts and R158 distribution notes
├── guest/
│   ├── gsi-x64/                     x64 GSI branch build scripts (patch vendor / initrd / userdata)
│   ├── kernel-x64/                  x64 KernelSU kernel build scripts, config, build records, KernelSU v3.3.2 source
│   └── arm64/                       ARM64 guest image/kernel build scripts, config, R158 verification tools
└── third_party/
    ├── aemu/                        aemu (Android emulator host-common, emu-36-1-release)
    ├── abseil/                      abseil-cpp source required for headers/libraries
    └── deps/                        glib / pixman / libffi and other dependency source archives plus SOURCES.md
```

---

## 2. Components and Upstream Baselines

| Component | Path | Upstream baseline | Notes |
| --- | --- | --- | --- |
| QEMU | `host/qemu/` | QEMU 11.1.90, commit `df41f099cdd016a026b85308fd9cb50a06aba7d4` (gitlab.com/qemu-project/qemu) | MSVC/clang-cl port; adds `hw/misc/p0_*`, `hw/net/virtio-wifi.c`, `goldfish_*` devices, `include/msvc-posix.h`, WHPX ARM64/multi-display/input/freeze-mask changes, and modifications across `hw/display`, `hw/input`, `ui/`, `target/*/whpx`, etc. |
| gfxstream | `host/gfxstream/` | `0eb17af5d0216fce174aa63abe6098367931a20f` (github.com/google/gfxstream) | Windows WGL backend, multi-display paint jobs, captured bitmaps, presentation signature export, etc.; roughly 39 modified files |
| p0mgr | `host/p0mgr/` | Project-owned | Win32/D3D11 manager; bundles third-party Dear ImGui 1.91.8 (MIT) |
| AmHelper | `host/amhelper/` | Project-owned | `AmHelper.java`, run by `app_process` with shell identity |
| HostIME | `host/hostime/` | Project-owned | `P0HostIme`, `P0CatalogServer/Service`, and related Android source and build scripts |
| KernelSU | `guest/kernel-x64/src/KernelSU-3.3.2/` | KernelSU v3.3.2 | Kernel integration source; kernel patches/configuration are in `guest/kernel-x64/` |
| aemu | `third_party/aemu/` | `7e11d40d0aa8ee3cfa8012c5eeaee01e1e765ccd` (emu-36-1-release) | T3-lite builds static libraries such as `aemu-host-common.lib` |
| abseil | `third_party/abseil/` | `000dabbd0c985dae5c40eb3a9531d4c8ee3f9d18` | Headers and libraries required to build QEMU/gfxstream |
| Third-party dependency sources | `third_party/deps/` | glib 2.88.0, pixman 0.46.4, libffi 3.5.2, pcre2 10.46, zlib 1.3.1, libpng 1.6.44, lz4 1.10.0, libxml2 2.9.2 | See `SOURCES.md` in that directory |
| Kernel upstream | Not included (downloaded by scripts) | x64: kernel/common `b66429556fb8` (android15-6.6); arm64: kernel/common `d0c43a640eab` | Build scripts download from android.googlesource.com and apply patches |
| GSI / system images | Not included | x64: AOSP API 36 `default/x86_64`; arm64: `google_apis;arm64-v8a` API 36 r07 | Scripts modify vendor/initrd/userdata |

`patches/` contains diffs relative to upstream (excluding files that upstream represents as symlinks, to avoid Windows newline/symlink diff failures) along with complete lists of modified and added files for code review.

---

## 3. Build Environment

| Tool | Version / path on the development machine | Purpose |
| --- | --- | --- |
| Visual Studio | VS 2022/2026 Community, MSVC v14.51, Windows SDK 10.0.26100.0 | MSVC runtime, `rc.exe`, `mt.exe` |
| LLVM/clang-cl | LLVM 23.1.6 (`llvm-msvc/`; the x86_64 version is used for both x64 and arm64 cross-compilation) | Builds gfxstream / aemu / QEMU |
| CMake + Ninja | Bundled with VS (CMake 4.2.x / Ninja 1.13.x) | gfxstream, aemu, T2 dependencies |
| Python | 3.13 + meson 1.12.1 + pkgconf 3.0.11 | QEMU configure / meson, dependency builds |
| Git for Windows | Its `usr/bin` is required (bash, sed, etc.) | QEMU configure |
| WSL2 Ubuntu | Ubuntu clang 21 / LLD 21 / gcc 15 | Builds the Android kernel |
| JDK 8 + JRE 17 + Android build-tools 30 + platform-34 `android.jar` | Development machine `output/p0/rro-tools/` | Builds `hostime.apk` and `p0am.dex` |
| Official Android Emulator 36.1/37.4.2 packages | Development machine `output/p0/emu/emulator/` | Provide runtime DLLs and import libraries generated from them (`work/SPIKE-A/import-libs`) |

**Path notes**: Some scripts retain absolute paths from the development machine (`F:\WorkBuddy\WSArebuild\...`, `D:\aemu36`, `D:\abseil36`, etc.). To reproduce the build, either restore the source tree under the same directory layout or update the path variables in the scripts, including `$Root`, `$Src`, `$LlvmBase`, `$GS`, `$GSB`, `$T3`, `$ImpLibs`, and `$T2Sysroot`.

### Build Order

1. **Third-party dependency sysroot (formerly `work/T2`)**
   - Extract `third_party/deps/*.tar.*` into `T2/src/`.
   - Run `host/scripts/deps/build_deps.ps1` (x64) or `build_deps_arm64.ps1` (arm64) to produce `T2/sysroot` (glib, pixman, libffi, pcre2, zlib, libpng, lz4, libxml2).
2. **aemu static libraries (formerly `work/T3-lite`)**
   - Run `host/scripts/build/build_t3lite.ps1`, changing the source location to `third_party/aemu` or retaining `D:\aemu36`, to produce `aemu-host-common.lib`, `aemu-base.lib`, `logging-base.lib`, etc.
3. **gfxstream (formerly `gfxstream-build-clangcl` / `gfxstream-build-clangcl-arm64`)**
   - Build `host/gfxstream` with clang-cl + Ninja + CMake using `BUILD_STANDALONE=ON` and `CMAKE_BUILD_TYPE=Release`. For arm64, add `CMAKE_SYSTEM_PROCESSOR=ARM64` for x64 clang-cl cross-compilation.
   - Outputs `gfxstream_backend.dll`, `gfxstream_backend_static.lib`, `gfxstream_host_common.lib`, and other static libraries.
   - Note: the gfxstream backend source includes modules that require code generation; follow the upstream CMake workflow.
4. **QEMU (formerly `work/T1`)**
   - Place `host/qemu/` at `work/T1/qemu-src-msvc`.
   - Review and adjust the paths in `host/scripts/build/build_msvc.ps1` (`$GSB`, `$T3`, `$ImpLibs`, `$T2Sysroot`, `$LlvmBase`, etc.). Import libraries in `$ImpLibs` are generated from exports of the official Android Emulator DLLs.
   - Run `build_msvc.ps1` (optionally with `-Arch arm64`).
   - **Every rebuild of the executable must be followed by running `host/scripts/mainline/setdpi.ps1`** to inject the PerMonitorV2 DPI manifest. Otherwise window sizing and scaling will be incorrect.
5. **p0mgr**: run `build.ps1` in `host/p0mgr/` (builds both x64 and arm64 by default; outputs go to `bin\`).
6. **AmHelper**: run `build-amhelper.ps1` in `host/amhelper/` to produce `p0am.dex` (depends on the `output/p0/rro-tools` directory layout).
7. **HostIME**: run `build-hostime.ps1` in `host/hostime/` to produce `hostime.apk` (depends on `output/p0/rro-tools`).
8. **Guest images**
   - x64 GSI: `guest/gsi-x64/make-gsi-branch.ps1` and its `scripts/` (patch vendor / initrd / userdata).
   - x64 kernel: in WSL, run `guest/kernel-x64/build-ksu-kernel.ps1` (which calls `scripts/build-ksu-kernel.sh`, downloads kernel/common, and integrates KernelSU), then `scripts/make-ksu-branch-images.sh` to generate initrd/vendor.
   - arm64: `guest/arm64/build-ksu-kernel-arm64.sh`, `make-vendor-raw36.sh`, `make-gsi-userdata36.sh`, etc.
9. **Run**: arrange the QEMU executable, `libgfxstream_backend.dll`, `slirp-0.dll`, official emulator `lib64` dependencies, `share/qemu` BIOS, images, and `initrd`/`vendor` according to the original `output/p0/api36/` layout, then run `host/scripts/mainline/launch-36-s3f.ps1` or `p0mgr.exe`. Paths such as `$img/$bios/$run/$log` in the scripts must also be adjusted for the local environment.

---

## 4. Not Included

The following items are not source code and are not included in this package. They must be obtained or built separately through their respective channels:

- **Build outputs**: `qemu-system-x86_64.exe` / `qemu-system-aarch64.exe`, `libgfxstream_backend.dll`, `p0mgr.exe`, `p0am.dex`, `hostime.apk`, `KernelSU.apk`, `ksud`, guest kernels, and images (`system.img`, `vendor*.img`, `initrd*`, `userdata`, `metadata`, `ramdisk`, etc.).
- **Official Android Emulator binaries**: official DLLs under `output/p0/emu/emulator/lib64/` (such as `libandroid-emu-*.dll`, `libabseil_dll.dll`, `liblibprotobuf.dll`, ANGLE/SwiftShader, etc.). The runtime also depends on them; download the official Android Emulator separately and comply with its license and NOTICE terms.
- **System image downloads**: the x64 mainline uses the AOSP API 36 `default/x86_64` image; the arm64 branch uses the `google_apis;arm64-v8a` API 36 r07 image, which contains proprietary Google components and **may not be redistributed**. It must be obtained from the Android SDK by the user.
- **Linux kernel source**: downloaded by build scripts from `android.googlesource.com/kernel/common` at the specified commits. This package contains only configuration, patch logic, and build scripts.
- **Toolchains and SDKs**: Visual Studio / MSVC, Windows SDK, LLVM, Python, JDK, Android SDK/build-tools, WSL toolchain, etc.
