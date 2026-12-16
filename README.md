# WSArebuild — Android on Windows 运行环境（主线源码包）

本目录是 WSArebuild 当前主线的完整源代码副本，用于对外开源发布。主线是一条在 Windows 上运行 Android（API 36）的技术路线：

- **宿主虚拟机**：QEMU 11.1.90（MSVC / clang-cl 原生构建，x64 走 WHPX 加速，另含 WoA ARM64 移植）
- **图形后端**：gfxstream（Apache-2.0，自编 `libgfxstream_backend.dll`，支持多显示、宿主 Direct3D11/OpenGL 呈现）
- **宿主管理器**：`p0mgr`（Win32 + Direct3D11 + Dear ImGui，负责启动实例、窗口/输入/外设桥接）
- **Guest 侧**：AOSP API 36 GSI / 镜像 + KernelSU 内置内核（x64 为定制 GSI，ARM64 为 stock emulator 镜像 + 自编内核）
- **Guest 代理**：`AmHelper`（`p0am.dex`，shell 身份常驻）与 `hostime.apk`（输入法 + 目录服务）

> 本包只包含**源码与构建脚本**，不包含编译产物、系统镜像、模拟器官方二进制和工具链，详见“未包含的内容”。

---

## 一、目录结构

```
open-source/
├── README.md                        本文件
├── LICENSES/                        各组件许可证原文与索引
├── patches/                         相对上游的 diff 与文件变更清单
│   ├── qemu-changes-vs-upstream.patch
│   ├── gfxstream-changes-vs-upstream.patch
│   ├── qemu-status-files.txt
│   └── gfxstream-status-files.txt
├── host/
│   ├── qemu/                        QEMU 11 分支完整源码（MSVC 移植 + P0 设备/渲染/输入/窗口适配）
│   ├── gfxstream/                   gfxstream 分支完整源码（WGL/Windows 后端、多显示等改动）
│   ├── p0mgr/                       宿主管理器源码（C++20 + Dear ImGui 1.91.8）
│   ├── amhelper/                    AmHelper.java（guest 代理，编译为 p0am.dex）
│   ├── hostime/                     HostIME / P0CatalogServer Android 应用源码
│   └── scripts/
│       ├── mainline/                x64 主线启动/联调脚本（launch/run/fhci/wifi-prep/net-boot/setdpi）
│       ├── build/                   QEMU 构建脚本（build_msvc.ps1）、msvc-shim、补丁、DPI 清单、T3-lite 脚本
│       ├── deps/                    T2 第三方依赖构建脚本、CMake 端口、交叉编译文件与报告
│       └── arm64/                   ARM64 主线启动脚本与 R158 分发包说明
├── guest/
│   ├── gsi-x64/                     x64 GSI 分支构建脚本（patch vendor / initrd / userdata）
│   ├── kernel-x64/                  x64 KernelSU 内核构建脚本、配置、构建记录、KernelSU v3.3.2 源码
│   └── arm64/                       ARM64 guest 镜像/内核构建脚本、配置、R158 验证工具
└── third_party/
    ├── aemu/                        aemu（Android emulator host-common，emu-36-1-release）
    ├── abseil/                      abseil-cpp（头文件/库构建所需源码）
    └── deps/                        glib / pixman / libffi 等第三方依赖源码包及 SOURCES.md
```

---

## 二、组件与上游基线

| 组件 | 本包路径 | 上游基线 | 说明 |
| --- | --- | --- | --- |
| QEMU | `host/qemu/` | QEMU 11.1.90，commit `df41f099cdd016a026b85308fd9cb50a06aba7d4`（gitlab.com/qemu-project/qemu） | MSVC/clang-cl 移植；新增 `hw/misc/p0_*`、`hw/net/virtio-wifi.c`、`goldfish_*` 设备、`include/msvc-posix.h`、WHPX ARM64/多显示/输入/冻结遮罩等改动；`hw/display`、`hw/input`、`ui/`、`target/*/whpx` 等多处修改 |
| gfxstream | `host/gfxstream/` | `0eb17af5d0216fce174aa63abe6098367931a20f`（github.com/google/gfxstream） | Windows WGL 后端、多显示 paint 任务、捕获位图、呈现签名导出等；约 39 个文件修改 |
| p0mgr | `host/p0mgr/` | 自有项目 | Win32/D3D11 管理器；内置第三方 Dear ImGui 1.91.8（MIT） |
| AmHelper | `host/amhelper/` | 自有项目 | `AmHelper.java`，由 `app_process` 以 shell 身份运行 |
| HostIME | `host/hostime/` | 自有项目 | `P0HostIme`、`P0CatalogServer/Service` 等 Android 源码与构建脚本 |
| KernelSU | `guest/kernel-x64/src/KernelSU-3.3.2/` | KernelSU v3.3.2 | 内核集成源码；内核补丁/配置见 `guest/kernel-x64/` |
| aemu | `third_party/aemu/` | `7e11d40d0aa8ee3cfa8012c5eeaee01e1e765ccd`（emu-36-1-release） | T3-lite 编译 `aemu-host-common.lib` 等静态库 |
| abseil | `third_party/abseil/` | `000dabbd0c985dae5c40eb3a9531d4c8ee3f9d18` | 构建 qemu/gfxstream 所需头文件与库 |
| 第三方依赖源码包 | `third_party/deps/` | glib 2.88.0、pixman 0.46.4、libffi 3.5.2、pcre2 10.46、zlib 1.3.1、libpng 1.6.44、lz4 1.10.0、libxml2 2.9.2 | 详见该目录 `SOURCES.md` |
| 内核上游 | 不随包（脚本自动下载） | x64: kernel/common `b66429556fb8`（android15-6.6）；arm64: kernel/common `d0c43a640eab` | 构建脚本会从 android.googlesource.com 下载并打补丁 |
| GSI / 系统镜像 | 不随包 | x64: AOSP API 36 `default/x86_64`；arm64: `google_apis;arm64-v8a` API 36 r07 | 脚本对其做 vendor/initrd/userdata 改造 |

`patches/` 下提供了相对上游的 diff（不含上游为符号链接的文件，避免 Windows 换行/链接差异导致 diff 失败）以及完整的修改/新增文件清单，便于代码审计。

---

## 三、构建环境

| 工具 | 版本/路径（原开发机） | 用途 |
| --- | --- | --- |
| Visual Studio | VS 2022/2026 Community，MSVC v14.51，Windows SDK 10.0.26100.0 | MSVC 运行库、`rc.exe`、`mt.exe` |
| LLVM/clang-cl | LLVM 23.1.6（`llvm-msvc/`，x86_64 版本同时用于 x64 和 arm64 交叉编译） | 构建 gfxstream / aemu / QEMU |
| CMake + Ninja | VS 自带（CMake 4.2.x / Ninja 1.13.x） | gfxstream、aemu、T2 依赖 |
| Python | 3.13 + meson 1.12.1 + pkgconf 3.0.11 | QEMU configure / meson、依赖构建 |
| Git for Windows | 需要其 `usr/bin`（bash、sed 等） | QEMU configure |
| WSL2 Ubuntu | Ubuntu clang 21 / LLD 21 / gcc 15 | 编译 Android 内核 |
| JDK 8 + JRE 17 + Android build-tools 30 + platform-34 `android.jar` | 原开发机 `output/p0/rro-tools/` | 编译 `hostime.apk` 与 `p0am.dex` |
| Android Emulator 36.1/37.4.2 官方包 | 原开发机 `output/p0/emu/emulator/` | 提供运行时 DLL 与生成 import libs（`work/SPIKE-A/import-libs`） |

**路径说明**：脚本中保留了原开发机的绝对路径（`F:\WorkBuddy\WSArebuild\...`、`D:\aemu36`、`D:\abseil36` 等）。复现时可以把本源码包按原目录结构放回这些路径，或者批量修改脚本中的 `$Root/$Src/$LlvmBase/$GS/$GSB/$T3/$ImpLibs/$T2Sysroot` 等变量。脚本里出现的用户名（如 `zyy08`）在公开发布前建议一并清理。

### 构建顺序

1. **第三方依赖 sysroot（原 `work/T2`）**
   - 解压 `third_party/deps/*.tar.*` 到 `T2/src/`；
   - 运行 `host/scripts/deps/build_deps.ps1`（x64）或 `build_deps_arm64.ps1`（arm64），产出 `T2/sysroot`（glib、pixman、libffi、pcre2、zlib、libpng、lz4、libxml2）。
2. **aemu 静态库（原 `work/T3-lite`）**
   - 运行 `host/scripts/build/build_t3lite.ps1`（源码来源改为 `third_party/aemu` 或保留 `D:\aemu36`），产出 `aemu-host-common.lib`、`aemu-base.lib`、`logging-base.lib` 等。
3. **gfxstream（原 `gfxstream-build-clangcl` / `gfxstream-build-clangcl-arm64`）**
   - 用 clang-cl + Ninja + CMake 构建 `host/gfxstream`，`BUILD_STANDALONE=ON`、`CMAKE_BUILD_TYPE=Release`；arm64 加 `CMAKE_SYSTEM_PROCESSOR=ARM64`（x64 clang-cl 交叉编译）；
   - 产出 `gfxstream_backend.dll` 以及 `gfxstream_backend_static.lib`、`gfxstream_host_common.lib` 等静态库；
   - 注意：gfxstream 后端源码包含需要代码生成的模块，按上游 CMake 流程执行即可。
4. **QEMU（原 `work/T1`）**
   - 将 `host/qemu/` 放到 `work/T1/qemu-src-msvc`；
   - 检查并修改 `host/scripts/build/build_msvc.ps1` 中的路径（`$GSB`、`$T3`、`$ImpLibs`、`$T2Sysroot`、`$LlvmBase` 等）；`$ImpLibs` 中的 import lib 由官方 Android Emulator 的 DLL 导出生成；
   - 运行 `build_msvc.ps1`（可选 `-Arch arm64`）；
   - **每次重建 exe 后必须运行 `host/scripts/mainline/setdpi.ps1`** 注入 PerMonitorV2 DPI 清单，否则窗口尺寸/缩放会出错。
5. **p0mgr**：在 `host/p0mgr/` 运行 `build.ps1`（默认同时构建 x64 与 arm64，产物在 `bin\`）。
6. **AmHelper**：在 `host/amhelper/` 运行 `build-amhelper.ps1`，产出 `p0am.dex`（依赖 `output/p0/rro-tools` 目录布局）。
7. **HostIME**：在 `host/hostime/` 运行 `build-hostime.ps1`，产出 `hostime.apk`（依赖 `output/p0/rro-tools`）。
8. **Guest 镜像**
   - x64 GSI：`guest/gsi-x64/make-gsi-branch.ps1` 及其 `scripts/`（patch vendor / initrd / userdata）；
   - x64 内核：在 WSL 中运行 `guest/kernel-x64/build-ksu-kernel.ps1`（调用 `scripts/build-ksu-kernel.sh`，下载 kernel/common 并集成 KernelSU），再用 `scripts/make-ksu-branch-images.sh` 生成 initrd/vendor；
   - arm64：`guest/arm64/build-ksu-kernel-arm64.sh`、`make-vendor-raw36.sh`、`make-gsi-userdata36.sh` 等脚本。
9. **运行**：按照原 `output/p0/api36/` 的布局放置 QEMU exe、`libgfxstream_backend.dll`、`slirp-0.dll`、官方 emulator `lib64` 依赖、`share/qemu` BIOS、镜像与 `initrd`/`vendor`，运行 `host/scripts/mainline/launch-36-s3f.ps1` 或 `p0mgr.exe`；各脚本内 `$img/$bios/$run/$log` 等路径同样需要按本地环境调整。

---

## 四、未包含的内容

以下内容不属于源码，本包未包含，需要按各自渠道获取或构建：

- **编译产物**：`qemu-system-x86_64.exe` / `qemu-system-aarch64.exe`、`libgfxstream_backend.dll`、`p0mgr.exe`、`p0am.dex`、`hostime.apk`、`KernelSU.apk`、`ksud`、guest 内核与各镜像（`system.img`、`vendor*.img`、`initrd*`、`userdata`、`metadata`、`ramdisk` 等）。
- **Android Emulator 官方二进制**：`output/p0/emu/emulator/lib64/` 下的官方 DLL（如 `libandroid-emu-*.dll`、`libabseil_dll.dll`、`liblibprotobuf.dll`、ANGLE/SwiftShader 等）。原工程运行时也依赖它们，需自行下载官方 Android Emulator 并遵守其许可证/NOTICE。
- **系统镜像下载**：x64 主线使用 AOSP API 36 `default/x86_64` 镜像；arm64 分支使用 `google_apis;arm64-v8a` API 36 r07 镜像（含 Google 专有组件，**不可再分发**，须用户自行从 Android SDK 获取）。
- **Linux 内核源码**：由构建脚本从 `android.googlesource.com/kernel/common` 下载指定 commit；本包只包含配置、补丁逻辑与构建脚本。
- **工具链与 SDK**：Visual Studio / MSVC、Windows SDK、LLVM、Python、JDK、Android SDK/build-tools、WSL 工具链等。

---

## 五、开源许可证约束（重点）

本项目的许可证选择**不是完全自由的**，因为宿主核心是 QEMU（GPLv2）的衍生作品，同时包含 Apache-2.0、MIT、BSD、LGPL、GPLv3 等多种第三方代码。以下为按目录/组件的许可证梳理（**非法律意见，正式发布前建议请法务/律师复核**）。

### 5.1 组件许可证一览

| 组件 | 许可证 | 主要义务 |
| --- | --- | --- |
| QEMU 11（整体） | **GPL-2.0**（整体）；个别文件为 BSD/MIT/LGPL 或 GPL-2.0-or-later，见 `LICENSES/QEMU-LICENSE-NOTICE.txt` | 分发二进制须提供完整对应源码与构建脚本；衍生作品须以 GPLv2 兼容许可发布；不得附加额外限制 |
| libslirp（QEMU `subprojects/slirp`） | BSD-3-Clause | 保留版权声明、条件与免责声明 |
| gfxstream | **Apache-2.0** | 保留 LICENSE/NOTICE；修改过的文件须标注修改；衍生作品按 Apache-2.0 分发 |
| aemu、abseil、FlatBuffers（随 QEMU 头的部分） | Apache-2.0 | 同上，保留声明 |
| Dear ImGui（p0mgr 内置） | MIT | 保留版权与许可声明 |
| KernelSU | `kernel/`、`uapi/` 为 **GPL-2.0-only**；其他目录为 **GPL-3.0-or-later** | 分发对应二进制时提供对应源码并遵守各自许可证 |
| Linux 内核（AOSP common） | GPL-2.0-only | 分发内核二进制时须提供对应源码、`.config`、补丁与构建脚本 |
| AOSP GSI / 系统组件 | 以 Apache-2.0 为主，另含多种开源许可证 | 保留 AOSP NOTICE 与许可证文本；不得使用 Google 专有应用 |
| glib 2.88 | LGPL-2.1-or-later | 保留声明；静态链接进 QEMU exe 时须确保用户可重链接（提供目标文件/静态库+源码，或改为动态库） |
| pixman / libffi / libxml2 / libpng / lz4 / pcre2 / zlib | MIT / BSD / 类 BSD / zlib 等宽松许可 | 保留各自版权与许可声明 |
| Android Emulator 官方 DLL（若随包分发） | Apache-2.0 + 第三方 NOTICE | 随包附 `LICENSES/Android-Emulator-LICENSE.txt`、`Android-Emulator-NOTICE.txt` / `.csv` |
| MSVC 运行库、JDK、LLVM、Android SDK 等工具 | Microsoft / GPLv2+CE / Apache-2.0-with-LLVM-exception 等 | 属于外部工具或运行库，按各自许可使用/分发，不属于本项目源码 |

### 5.2 对“开源协议选择”的直接结论

1. **整个项目不能选用 MIT / Apache-2.0 / 专有 / “仅学习使用”等协议来覆盖 QEMU 相关部分。**
   QEMU 作为整体以 GPLv2 发布；你分发的 `qemu-system-*.exe` 及其修改（`hw/misc/p0_*`、`virtio-wifi`、`goldfish_*`、MSVC 移植改动等）属于 QEMU 衍生作品。根据 GPLv2，分发二进制时必须：
   - 以 GPLv2 兼容许可提供完整对应源码（含你的修改和构建脚本）；
   - 允许接收者再分发与修改；
   - 不得在许可证上附加“禁止商用”“仅限学习”等额外限制。

2. **建议采用分层许可（最现实）：**
   - `host/qemu/` 及你对 QEMU 的修改：**GPL-2.0**（建议与 QEMU 一致；至少是 GPL-2.0 兼容）；
   - `host/gfxstream/` 的修改：**Apache-2.0**（不能改成 GPLv2，因为 Apache-2.0 不是你的版权，且 Apache-2.0 本身要求衍生作品保持 Apache-2.0）；
   - `host/p0mgr/`、`host/amhelper/`、`host/hostime/`：属于独立程序，可自行选择 **MIT / Apache-2.0**（宽松）或 **GPL-2.0**（与主程序保持一致）；若选宽松许可，保留 Dear ImGui 的 MIT 声明即可；
   - `guest/kernel-x64/src/KernelSU-3.3.2/`：保持上游许可（`kernel/`、`uapi/` 为 GPL-2.0-only，其余 GPL-3.0-or-later）；
   - `third_party/` 与 `LICENSES/` 中的第三方代码：保持各自原许可证，不再单独“统一”。
   - 如果你希望整个仓库只挂一个总许可证，**GPL-2.0 是最稳妥的选择**（同时保留各第三方目录内的原许可证与 NOTICE）。

3. **几个必须在发布前处理的兼容性风险：**
   - **Apache-2.0 与 GPL-2.0 不兼容**（FSF 的立场：Apache-2.0 只与 GPLv3 兼容）。当前 `build_msvc.ps1` 把多个 gfxstream 静态库链接进了 `qemu-system-*.exe`（同时运行时又加载 `libgfxstream_backend.dll`）。严格解释下，这属于把 Apache-2.0 代码静态并入 GPLv2 二进制，存在许可证冲突风险。建议发布前改为只通过独立的 `libgfxstream_backend.dll`（动态加载/独立模块边界）使用 gfxstream、去掉静态链接；或者请律师评估后再发布。不要简单地把 gfxstream 源码改标为 GPLv2。
   - **glib（LGPL-2.1-or-later）静态链接**：目前 T2 sysroot 是 `/MT` 静态库并链接进 QEMU exe。LGPL 要求接收者能够替换/重链接修改后的库；发布时需提供可重链接手段（目标文件/静态库+源码，或改为动态 DLL），并保留 LGPL 文本与声明。
   - **内核与 KernelSU**：分发自编内核二进制时，必须提供 kernel/common 对应 commit 的完整源码（或有效的源码获取方式）、`.config`、集成补丁与构建脚本；KernelSU 的 `kernel/`、`uapi/` 是 GPL-2.0-only（与内核一致），`userspace/` 等是 GPL-3.0-or-later，两者按各自目录保留许可即可（不要删掉上游 LICENSE）。
   - **Apache-2.0 修改标注**：Apache-2.0 第 4(b) 条要求对修改过的文件加显著修改说明。发布前请检查 gfxstream（以及其他 Apache-2.0 文件）改动过的文件头，补充如 `Modified by WSArebuild, 2026` 的说明。
   - **运行时依赖的官方 Android Emulator DLL**：若随安装包分发，请附带其 `LICENSE` 与 `NOTICE.txt`（`LICENSES/` 已收集）；不要分发 `google_apis` 系统镜像或任何 Google 专有组件。
   - **商标**：`Android` 是 Google 商标，`QEMU` 是 Fabrice Bellard 的商标，`Windows`/`WSA` 是 Microsoft 商标。产品命名请避免暗示官方背书，说明中注明 “for Android” 及非官方声明。

4. **本包本身**：目前只收集了源码和许可证原文，**尚未替你的自有代码选定/写入最终 LICENSE 文件**；请按上面的建议在发布前添加根 `LICENSE`、在自有源文件加 SPDX 头，并在仓库说明中保留第三方许可证与 NOTICE。

### 5.3 发布前检查清单

- [ ] 为自有代码确定许可证并添加 `LICENSE` / SPDX 头（QEMU 相关必须 GPLv2 兼容）；
- [ ] 为修改过的 Apache-2.0 文件（gfxstream 等）添加修改说明；
- [ ] 处理 gfxstream 静态链接与 GPLv2 的兼容性问题（改为独立 DLL / 去静态链接 / 法律意见）；
- [ ] 处理 glib 等 LGPL 静态链接的可重链接要求；
- [ ] 确认发布二进制与源码版本完全对应，并随二进制提供对应源码获取方式；
- [ ] 内核发布方案：附 kernel/common 源码或明确 commit + 补丁 + `.config` + 构建脚本；
- [ ] 清理脚本里的本机绝对路径、用户名（如 `zyy08`、`F:\WorkBuddy`）及内部记录；
- [ ] 汇总第三方 NOTICE（尤其若分发官方 Android Emulator DLL）；
- [ ] 商标与非官方声明检查。