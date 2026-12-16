# 许可证原文索引

本目录收集主线源码所涉及的主要开源许可证原文与 NOTICE 文件。各组件目录内原有的 LICENSE/COPYING 文件（QEMU、gfxstream、aemu、abseil、ImGui、libslirp、KernelSU、第三方依赖源码包）均保留未动。

| 文件 | 对应组件 / 用途 |
| --- | --- |
| `GPL-2.0.txt` | QEMU 整体许可证（GNU GPL v2） |
| `QEMU-LICENSE-NOTICE.txt` | QEMU 顶层 LICENSE 说明（整体 GPLv2，个别文件 BSD/MIT/LGPL/TCG 等） |
| `GPL-2.0-KernelSU-kernel.txt` | KernelSU `kernel/`、`uapi/` 目录（GPL-2.0-only） |
| `GPL-3.0-KernelSU.txt` | KernelSU 其余目录（GPL-3.0-or-later） |
| `Apache-2.0.txt` | gfxstream（Apache-2.0） |
| `Apache-2.0-aemu.txt` | aemu（Apache-2.0） |
| `Apache-2.0-abseil.txt` | abseil-cpp（Apache-2.0） |
| `MIT-imgui.txt` | Dear ImGui（MIT，p0mgr `third_party/imgui`） |
| `BSD-3-Clause-libslirp.txt` | QEMU `subprojects/slirp`（BSD-3-Clause） |
| `Android-Emulator-LICENSE.txt` | 官方 Android Emulator 二进制（Apache-2.0） |
| `Android-Emulator-NOTICE.txt` / `.csv` | 官方 Android Emulator 二进制附带的第三方 NOTICE 汇总 |

其他第三方依赖（glib 2.88、pixman 0.46.4、libffi 3.5.2、pcre2 10.46、zlib 1.3.1、libpng 1.6.44、lz4 1.10.0、libxml2 2.9.2）的许可证原文见 `third_party/deps/` 下各自源码包内的 `LICENSE`/`COPYING` 文件；其许可证分别为 LGPL-2.1-or-later、MIT、MIT、BSD-3-Clause、zlib、libpng、BSD-2-Clause、MIT。

> 完整的许可证约束说明与发布前检查清单见根目录 `README.md` 第五节。本文件仅为文件索引，不构成法律意见。