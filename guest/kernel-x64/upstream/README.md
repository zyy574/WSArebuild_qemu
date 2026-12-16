# Kernel upstream sources (x64)

These archives are the exact upstream inputs used to build the x64 `kernel-ranchu` image.
They are kept next to the build scripts so a build does not depend on network access.
License texts are also available under `LICENSES/third-party/linux-kernel-b66429556fb8/`.

| Archive | Upstream | Revision | SHA-256 |
| --- | --- | --- | --- |
| `kernel-common-b66429556fb8.tar.gz` | https://android.googlesource.com/kernel/common (`android15-6.6`) | `b66429556fb8` | `5bcd797cfddbd25b8b794ea1bc53f538622989a07a00c6c7dc2e2cd9670a06c8` |
| `common-modules-virtual-device-211d96f861e1d6061ecb6bbe6e289ce8bf144290.tar.gz` | https://android.googlesource.com/kernel/common-modules/virtual-device | `211d96f861e1d6061ecb6bbe6e289ce8bf144290` | `354830f84288df5cb80171bfb88e0bd87de127a4c464effdf1b348f7566a9ce4` |

Source URLs:

- https://android.googlesource.com/kernel/common/+archive/b66429556fb8.tar.gz
- https://android.googlesource.com/kernel/common-modules/virtual-device/+archive/211d96f861e1d6061ecb6bbe6e289ce8bf144290.tar.gz

## License

- The Linux kernel is provided under `GPL-2.0 WITH Linux-syscall-note`.
  See `COPYING` and `LICENSES/` in `LICENSES/third-party/linux-kernel-b66429556fb8/` (extracted from the archive).
- The `virtual-device` connector follows the kernel's licensing (`GPL-2.0`).
- Local modifications made by this project are described in `guest/kernel-x64/scripts/build-ksu-kernel.sh`,
  `guest/kernel-x64/kernel-build-record.txt`, and the KernelSU integration under `guest/kernel-x64/src/KernelSU-3.3.2/`.

## Build notes

`guest/kernel-x64/scripts/build-ksu-kernel.sh` automatically uses these bundled archives when present
(override with `KERNEL_COMMON_TAR` / `VIRTUAL_DEVICE_TAR`) and falls back to downloading the same revision.
Extract the kernel archive on a case-sensitive filesystem (for example WSL's native ext4), not directly on NTFS:
several kernel files differ only by case.
Build output defaults to `$KSU_BUILD_DIR/out`; override with `KSU_OUT_DIR`.