# AOSP / GSI image provenance (x64)

System and vendor images are **not** included in the source repository (the system image is about 2 GiB).
This document records their upstream inputs, hashes, and the corresponding license notice.

## AOSP API 36 system image package

The x64 baseline uses the Android SDK package metadata copied from:

- SDK package path: `system-images;android-36;default;x86_64`
- Display name: `Intel x86_64 Atom System Image`
- API level: 36, tag `default`, ABI `x86_64`, revision major 2
- Package metadata: `upstream/package.xml` (includes the SDK license text)
- Google SDK repository: https://dl.google.com/android/repository/sys-img/android/sys-img2-*.xml
- Obtain with: `sdkmanager "system-images;android-36;default;x86_64"`

The third-party notices shipped with the original system image are copied to
`../../../../LICENSES/AOSP-API36-system-image-NOTICE.txt` (source: the SDK image directory's `NOTICE.txt`).

The mainline x64 `system.img` was later replaced with the AOSP GSI build described below. The original
`vendor.img` is the input to the vendor patch pipeline (`guest/gsi-x64/scripts/patch-gsi-vendor.sh`); the
ramdisk/kernel inputs come from the same API 36 package and the bundled kernel source.

Original AOSP package input hashes (before local replacement), for reference:

- stock `vendor.img`: `7642724c862f2308d9652354b61b4430d37acfaf51ebe8a9579d8d3f692c6087`
- stock `system.img` (API 36 default/x86_64): `3ff720a15bd1715be206ca954448e8fb0f6353477bf11eb451734cabc296262a`
  (this hash also matches the GSI system image used by the mainline branch)

## GSI system image

- GSI archive: `aosp_x86_64-exp-BP2A.250605.031.A3-13578795-47b1a5bc.zip`
- Build: `BP2A.250605.031.A3`, build ID `13578795`
- Archive SHA-256: `47b1a5bc29f31ffb451e9bb96cf30ce200498d5aa4258d75ec8b80a22adaf0e5`
- Enforced by `guest/gsi-x64/make-gsi-branch.ps1` (`$expectedSha`)
- GSI images are distributed by the Android Open Source Project under the Apache-2.0 license and AOSP notices;
  the AOSP NOTICE text is included in `../../../../LICENSES/AOSP-API36-system-image-NOTICE.txt`.

The GSI archive is not included in this repository; pass its path to `make-gsi-branch.ps1 -GsiZip <path>`
or set `WSAREBUILD_ROOT` so the script can find it in your workspace.

## Mainline release image hashes (x64, API 36)

These are the outputs of the mainline build pipeline (provided in the separate `release` package, not in
this source tree). They are listed here so a published binary can be matched to this source:

| File | SHA-256 |
| --- | --- |
| `system.img` (GSI + ARM64 NDK translation layer) | `79a36c0a32273c281986cb46f9e331f4ae57fd51a8f37d2a8d0cbb20530a34b6` |
| `vendor-patched120.img` (radio noril + ARM64 ABI properties; Vulkan HAL temporarily removed, see Vulkan ticket) | `d794251fa0256ea3ce92373d9066915eaa5ca5369f3366692bb842978e2e2e07` |
| `kernel-ranchu` (KernelSU built-in) | `90865d22aad6dd9e85d90934b023eb501ca71533d746ac0063832dc7f1488cc4` |
| `initrd-36s3` | `0c622d43396918c5d8805433b4116234065d92f949a776fc464e34a0d7b0e079` |

## ARM64 application compatibility layer (x64 mainline)

The x64 system image additionally carries the Android native-bridge NDK translation layer for
`arm64-v8a` applications. Inputs were extracted from the official Android 16 / API 36 Google APIs +
Google Play x86_64 image package:

- Archive: `x86_64-36_r07.zip` (`system-images;android-36;google_apis_playstore;x86_64`, revision 7)
- Archive SHA-256: `279c419c2829627e2bb95104f47e6de02ca9d14774506195d5db93d71bd583c8`
- Files added to `system.img`: `libndk_translation.so` and its proxy libraries,
  `libberberis_exec_region.so`, `/system/lib64/arm64/*`, `/system/bin/arm64/app_process64` and
  `linker64`, `ndk_translation_program_runner_binfmt_misc_arm64`, `ndk_translation.rc`,
  `binfmt_misc/*`, `ld.config.arm*.txt`, and `cpuinfo.arm*.txt`.
- Properties updated in `system/build.prop`, `vendor/build.prop`, and `odm/etc/build.prop` to expose
  `x86_64,arm64-v8a` and enable `libndk_translation.so`.
- Only arm64-v8a is supported; the upstream API 36 image does not include a 32-bit ARM runner.
- Upstream notices: `Google-API36-NDK-Translation-NOTICE.txt` (derived from the upstream
  `/system/etc/NOTICE.xml.gz`; the relevant files carry Apache-2.0 and Chromium BSD-style notices).
- Reproducible patch scripts: `guest/gsi-x64/scripts/arm64-compat/`.
- `libndk_translation.so` patched by `patch-ndk-restorer.py` (2-byte NOP at offset `0x3430f8`, SHA-256 `843f789d9890ab653bdaf08c6cd122b69fb113d3557140c8a3e03a259e0f14ae`) to tolerate non-canonical host x86_64 `sa_restorer` (CoolApk `libucrash.so` SIGABRT fix).

## Build inputs bundled in this repository

- Kernel source: `guest/kernel-x64/upstream/kernel-common-b66429556fb8.tar.gz`
- Kernel virtual-device modules: `guest/kernel-x64/upstream/common-modules-virtual-device-211d96f861e1d6061ecb6bbe6e289ce8bf144290.tar.gz`
- Kernel config: `guest/kernel-x64/kernel-ranchu.stock.config`
- KernelSU v3.3.2 source: `guest/kernel-x64/src/KernelSU-3.3.2/`
- Vendor/initrd/userdata patch scripts: `guest/gsi-x64/scripts/`
- Image pipeline scripts: `guest/gsi-x64/make-gsi-branch.ps1`, `guest/kernel-x64/scripts/make-ksu-branch-images.sh`