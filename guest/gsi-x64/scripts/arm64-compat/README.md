# x64 ARM64 (arm64-v8a) application compatibility layer

These scripts add the Android native-bridge `libndk_translation` layer from the official Android 16 /
API 36 Google APIs + Google Play x86_64 system image to the x64 mainline images.

The upstream image binaries are **not** stored in this repository. To recreate the x64 ARM64
compatibility images, obtain `x86_64-36_r07.zip`
(`system-images;android-36;google_apis_playstore;x86_64`, SHA-256
`279c419c2829627e2bb95104f47e6de02ca9d14774506195d5db93d71bd583c8`) and extract its system image.

## Required staging layout

Create a `staging/` directory next to `patch-system-img.sh` containing the files copied from the
upstream system image:

```
staging/system/lib64/libndk_translation*.so
staging/system/lib64/libberberis_exec_region.so
staging/system/lib64/arm64/*                    (56 ARM64 system libraries)
staging/system/bin/ndk_translation_program_runner_binfmt_misc_arm64
staging/system/bin/arm64/app_process64
staging/system/bin/arm64/linker64
staging/system/etc/init/ndk_translation.rc
staging/system/etc/binfmt_misc/*
staging/system/etc/ld.config.arm.txt
staging/system/etc/ld.config.arm64.txt
staging/system/etc/cpuinfo.arm.txt
staging/system/etc/cpuinfo.arm64.txt
```

The upstream system image is EROFS; on Linux extract it with `dump.erofs` / `fsck.erofs` (or mount
the super partition) and copy the matching files into the layout above.

## Usage

```bash
# 1) Patch the GSI system.img (ext4) in place.
# patch-system-img.sh also runs patch-ndk-restorer.py on the staging
# libndk_translation.so before writing it into the image.
bash patch-system-img.sh /path/to/system.img

# 2) Patch the vendor image (1 MiB pad + 97 MiB ext4 + 1 MiB pad) in place.
bash patch-vendor-buildprop.sh /path/to/vendor-patched120.img
```

`patch-ndk-restorer.py` patches the upstream Android 16 / API 36 `libndk_translation.so`
(SHA-256 `fbadc774...9776d`, output `843f789d...4ae`). It replaces the 2-byte `jne` at file
offset `0x3430f8` in `GuestSignalAction::Change` with two NOPs so
`ConvertHostSigactionToGuest()` tolerates a non-canonical host x86_64 `sa_restorer` instead of
aborting with `Unknown x86_64 sa_restorer in host sigaction!` (seen with CoolApk's
`libucrash.so` signal registration). The guest copy already strips `SA_RESTORER` and clears
`sa_restorer`.

`patch-system-img.sh` writes the translation libraries, ARM64 runtime files, init/binfmt config,
`ld.config.arm64.txt`, and updates `/system/build.prop`. `patch-vendor-buildprop.sh` updates
`/build.prop` and `/odm/etc/build.prop` so `ro.product.cpu.abilist` reports `x86_64,arm64-v8a`.

Limitations: only `arm64-v8a` (64-bit ARM) is supported; 32-bit `armeabi-v7a` is not supported by the
upstream API 36 image. See `LICENSES/Google-API36-NDK-Translation-NOTICE.txt` for upstream notices.