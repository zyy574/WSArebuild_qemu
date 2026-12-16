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
| `system.img` (GSI) | `3ff720a15bd1715be206ca954448e8fb0f6353477bf11eb451734cabc296262a` |
| `vendor-patched120.img` | `7bc115b0754f53709fe0f775b928a27c14a3cd5213ec7eed06b6ccb0f3e75c14` |
| `kernel-ranchu` (KernelSU built-in) | `90865d22aad6dd9e85d90934b023eb501ca71533d746ac0063832dc7f1488cc4` |
| `initrd-36s3` | `0c622d43396918c5d8805433b4116234065d92f949a776fc464e34a0d7b0e079` |

## Build inputs bundled in this repository

- Kernel source: `guest/kernel-x64/upstream/kernel-common-b66429556fb8.tar.gz`
- Kernel virtual-device modules: `guest/kernel-x64/upstream/common-modules-virtual-device-211d96f861e1d6061ecb6bbe6e289ce8bf144290.tar.gz`
- Kernel config: `guest/kernel-x64/kernel-ranchu.stock.config`
- KernelSU v3.3.2 source: `guest/kernel-x64/src/KernelSU-3.3.2/`
- Vendor/initrd/userdata patch scripts: `guest/gsi-x64/scripts/`
- Image pipeline scripts: `guest/gsi-x64/make-gsi-branch.ps1`, `guest/kernel-x64/scripts/make-ksu-branch-images.sh`