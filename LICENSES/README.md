# License and Notice Index

This directory collects the main open-source license texts and NOTICE files for the mainline source
package. Original LICENSE/COPYING files inside component directories (QEMU, gfxstream, aemu, abseil,
Dear ImGui, libslirp, KernelSU, and the third-party dependency archives) are kept intact.

## Main components

| File | Component / purpose |
| --- | --- |
| `GPL-2.0.txt` | QEMU overall license (GNU GPL v2) |
| `QEMU-LICENSE-NOTICE.txt` | QEMU top-level LICENSE note (overall GPLv2; some files BSD/MIT/LGPL/TCG, etc.) |
| `GPL-2.0-KernelSU-kernel.txt` | KernelSU `kernel/` and `uapi/` (GPL-2.0-only) |
| `GPL-3.0-KernelSU.txt` | Remaining KernelSU directories (GPL-3.0-or-later) |
| `Apache-2.0.txt` | gfxstream (Apache-2.0) |
| `Apache-2.0-aemu.txt` | aemu (Apache-2.0) |
| `Apache-2.0-abseil.txt` | abseil-cpp (Apache-2.0) |
| `MIT-imgui.txt` | Dear ImGui (MIT, `host/p0mgr/third_party/imgui`) |
| `BSD-3-Clause-libslirp.txt` | QEMU `subprojects/slirp` (BSD-3-Clause) |
| `LGPL-2.1.txt` | LGPL-2.1-only text (reference; glib is LGPL-2.1-or-later) |
| `LGPL-2.1-or-later.txt` | LGPL-2.1-or-later text (glib 2.88 and other LGPL-2.1+ components) |
| `Android-Emulator-LICENSE.txt` | Official Android Emulator binaries (Apache-2.0) |
| `Android-Emulator-NOTICE.txt` / `.csv` | Third-party NOTICE summary shipped with official Android Emulator binaries |
| `AOSP-API36-system-image-NOTICE.txt` | NOTICE shipped with the AOSP API 36 `default/x86_64` system image package |
| `Google-API36-NDK-Translation-NOTICE.txt` | Notices for the ARM64 native-bridge / `libndk_translation` files extracted from the official Google APIs/Play API 36 x86_64 system image |

## Third-party dependency archives (`third_party/deps`)

Full license texts extracted from the upstream archives are under `third-party/`:

| Directory | Component | License |
| --- | --- | --- |
| `third-party/glib-2.88.0/` | glib 2.88.0 | LGPL-2.1-or-later (`COPYING`, `LICENSES/`) |
| `third-party/pixman-0.46.4/`, `third-party/pixman-0.34.0/` | pixman | MIT (`COPYING`) |
| `third-party/libffi-3.5.2/` | libffi 3.5.2 | MIT (`LICENSE`, `LICENSE-BUILDTOOLS`) |
| `third-party/pcre2-10.46/` | PCRE2 10.46 | BSD-3-Clause (`COPYING`, `LICENCE.md`) |
| `third-party/zlib-1.3.1/` | zlib 1.3.1 | zlib (`LICENSE`) |
| `third-party/libpng-1.6.44/` | libpng 1.6.44 | libpng (`LICENSE`) |
| `third-party/lz4-1.10.0/` | lz4 1.10.0 | BSD-2-Clause (`LICENSE`) |
| `third-party/libxml2-2.9.2/` | libxml2 2.9.2 | MIT (`Copyright`) |
| `third-party/linux-kernel-b66429556fb8/` | Linux kernel/common `b66429556fb8` | GPL-2.0 WITH Linux-syscall-note (`COPYING`, `LICENSES/`) |

> For full license obligations and the pre-release checklist, see Section 5 of the root `README.md`
> (or `README.en.md`). This file is only an index and is not legal advice.