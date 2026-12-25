# WSArebuild — Windows 上的 Android 运行环境

WSArebuild 是一套基于 QEMU 的开源 Android on Windows 运行环境，支持 **x64（WHPX）** 与 **Windows on ARM（WoA ARM64）**，提供接近原生桌面应用的窗口、输入、图形加速和内存回收体验，并内置 KernelSU。

当前项目处于**可用测试阶段**：核心的启动、图形、窗口、输入和空闲停机链路已经打通，现阶段重点放在兼容性、性能优化和发行体验上。

## 核心优势

- **大小核调度更合理**：把 Windows 的 P 核 / E 核正确映射给 Android，前台应用优先使用大核、后台任务留给小核；管理器里可以直接调整 P 核 / E 核数量，默认 4 大核 + 4 小核（小核不足时按实际数量开启），避免前台应用被错误地调度到小核上。
- **挂机几乎不占资源，回来很快**：没有任何可见窗口一段时间（默认 90 秒）后自动压缩内存并暂停实例。实测任务管理器工作集：管理器自身约 **56 MB（x64）/ 68 MB（ARM，200% 缩放）**，实例本体 QEMU 暂停并裁剪后约 **2 MB（1.6～1.8 MB）**，CPU 基本为 0；重新打开应用时约 1～5 秒恢复画面。zram 默认按 Guest 最大内存的 100% 配置，可在管理器中调整，最高 150%。
- **高刷流畅，3D 直通显卡**：支持 120Hz 上屏，应用画面通过 gfxstream 直接走宿主显卡（零拷贝），已打通 WGL → GLES 与 Vulkan 加速；NVIDIA、AMD 显卡均实测正常，Intel 核显的图形加速路径尚未实测。
- **像桌面软件一样开应用**：最多同时打开 3 个独立应用窗口，支持拖动、缩放、最小化与关闭；可以直接使用 Windows 输入法向 Android 应用输入中文，无需在 Guest 内安装输入法。
- **不依赖系统应用能力**：自由窗口、输入法直输等功能不依赖特定系统应用或厂商 ROM，理论上任何 GSI 都可以通过适配获得这些能力。
- **浏览器内链直通**：应用内 `http/https` 链接通过配套组件 `com.p0.hostbrowser` 转到 Windows 默认浏览器打开（只拦截 VIEW Intent，WebView 内跳转不经过）；管理器可开关直通、检查/安装更新组件、设置或取消默认浏览器。x64 种子镜像已预置组件与默认浏览器角色，ARM64 尚未实机验证。
- **下载目录与宿主同目录互通**：默认把宿主机「下载」目录与 Guest 的 `/sdcard/Download` 设为同一个目录，双向实时读写并可被 MediaStore 索引（由 Guest 侧 root 用户态 FUSE 守护 `p0fsd` 挂载到 `/data/media/0/Download`，不改 QEMU/镜像）；管理器还可按需开启文档、图片、音乐、视频与 1 个自定义共享目录（默认关闭，走 SAF），删除默认进入 Windows 回收站。同目录挂载需要 root（主线 x64/ARM64 内核已集成 KernelSU）。
- **支持 Windows on ARM**：原生 ARM64 版本可在 Snapdragon 8cx Gen 3 等 WoA 设备上运行，已验证启动、120Hz 呈现、输入与内存回收；WoA 的 Vulkan 加速尚未实测。
- **自带 KernelSU**：x64 与 ARM64 内核均集成 KernelSU，无需额外刷入即可使用 root 能力。

## 功能进度矩阵

图例：✅ 已实现并实测　◐ 已实现，仅部分路径验证　未测 对应硬件或路径尚未实测　计划中 尚未实现　— 不适用

| 平台 / GPU | 异构 CPU 映射 | 空闲回收与停机 | 120Hz 上屏 | WGL → GLES | Vulkan 加速 | 零拷贝 GPU | 自由窗口 ≤3 | 输入法直输 | KernelSU | WoA 支持 | 任意 GSI 快速适配（计划） | 浏览器内链直通 | 文件系统共享 | GLES/Vulkan 增强（计划） |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| x64 + NVIDIA | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — | 计划中 | ✅ | ✅（同目录挂载） | 计划中 |
| x64 + AMD | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | — | 计划中 | ✅ | ✅（同目录挂载） | 计划中 |
| x64 + Intel | ✅ | ✅ | ✅ | 未测 | 未测 | 未测 | ✅ | ✅ | ✅ | — | 计划中 | ✅ | ✅（同目录挂载） | 计划中 |
| ARM64 + 8cx Gen 3 | ✅ | ✅ | ✅ | ✅ | 未测 | ✅（GL 路径） | ✅ | ✅ | ✅ | ✅（Vulkan 未测） | 计划中 | 未测 | 未测 | 计划中 |

说明：

- x64 NVIDIA 与 AMD 已实测，AMD 结果与 NVIDIA 基本一致。
- Intel 核显的 WGL → GLES、Vulkan 与零拷贝 GPU 路径尚未单独实测；x64 的通用能力（含浏览器内链直通、文件共享）由同一条 x64 主线提供。
- ARM64 8cx Gen 3 已支持 GL 零拷贝路径与 120Hz 呈现，Vulkan 加速尚未实测；浏览器内链直通与文件共享尚未在 ARM64 实机验证。
- 浏览器内链直通：应用内 `http/https` 的 VIEW Intent 由默认浏览器角色交给 `com.p0.hostbrowser`，经宿主 p0mgr 的 17006 端口桥接（占用时自动回退后续端口）转交 Windows 默认浏览器打开，Activity 随即结束；管理器内提供直通总开关、组件状态、重新检查、安装/更新组件、设为默认与取消默认。宿主不可达或超时约 1.5 秒时回退到 Guest 内其他浏览器（如有），否则 Toast 提示；`P0MGR_BROWSER=0` 可临时禁用。x64 种子镜像已预置组件与 BROWSER 角色，ARM64 尚未实机验证；只拦截 VIEW Intent，WebView 内跳转不经过，未覆盖 OAuth/Custom Tabs 回跳链路。
- 文件系统共享：默认只把宿主「下载」目录与 Guest 的 `/sdcard/Download` 变成同一个目录（双向实时读写、可被 MediaStore 索引），由管理器里的宿主文件服务（127.0.0.1:17007）+ SAF 组件 `com.p0.hostfiles` + Guest 侧 root FUSE 守护 `p0fsd`（挂到 `/data/media/0/Download`）组成；管理器可另行开启「文档 / 图片 / 音乐 / 视频」与 1 个自定义目录（默认关，仅 SAF），删除默认进 Windows 回收站，只读目录的写入在宿主侧拒绝。仅支持带 root 的环境（主线内核已集成 KernelSU）；无 root 环境不做镜像同步兜底，不运行 p0fsd、仅保留可用 SAF；x64 已实机验证同目录挂载、双向读写、MediaStore 扫描与退出卸载，ARM64 尚未实机验证。
- “计划中”功能尚未实现，包括：任意 GSI 快速适配，以及进一步的 GLES 优化与更全面的 Vulkan 覆盖。

## 快速开始

1. 从 Releases 下载对应架构的发行包（`WSArebuild-V0.5.1-x64.zip` 或 `WSArebuild-V0.5.1-arm64.zip`）。
2. 将压缩包完整解压到**可写**目录（例如 `D:\WSArebuild`，不要放在只读目录）。
3. 运行根目录的 `WSArebuildSetup.exe`（或 `install.cmd`）。安装程序会：
   - 检测 Windows 虚拟机平台 / WHPX、WGL（OpenGL）与 Vulkan；
   - 按本机配置写入默认设置（内存：≤16GB 取一半，>16GB 取 8GB；CPU：P 核数量，上限 6）；
   - 首次展开 `run\ud-userdata.qcow2`（64GB 稀疏 qcow2，不覆盖已有数据），显示安装进度并在完成后提示；
   - 在解压目录根目录创建管理器快捷方式 `WSArebuild管理器.lnk`；
   - 可选择注册当前用户登录自启动与卸载项。
   - WoA 设备若缺少 WGL，请先安装“OpenCL 和 OpenGL 兼容包（OpenGL Compatibility Pack）”。
4. 双击根目录的 `WSArebuild管理器.lnk` 启动管理器（等价于运行 `p0mgr\bin\<arch>\p0mgr.exe`），再从管理器中启动应用。
5. 卸载：运行根目录的 `uninstall.cmd`（或 `WSArebuildSetup.exe --uninstall`），会移除自启动 / 卸载注册表项，并询问是否删除生成的数据。

运行时不需要 PowerShell 或 Python。

发行包 `tools\` 已带 `hostbrowser.apk`、`hostfiles.apk` 与 `p0fsd-x64` / `p0fsd-arm64`：浏览器内链直通与默认的下载目录同目录共享在首次 attach 时自动完成组件安装/配置/挂载；其余共享目录可在管理器的「文件共享」选项中按需开启（需 root）。

> 本仓库主要包含源码与构建脚本，不包含编译产物、系统镜像、Android Emulator 官方二进制和工具链，详见“未包含的内容”。

---

## 一、目录结构

```text
WSArebuild/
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
│   ├── hostbrowser/                 HostBrowser（com.p0.hostbrowser）Android 应用源码
│   ├── hostfiles/                   HostFiles（com.p0.hostfiles）SAF DocumentsProvider 源码
│   ├── p0fsd/                       guest 侧用户态 FUSE 守护（同目录共享挂载，C 无 libc 双架构）
│   └── scripts/
│       ├── mainline/                x64 主线启动/联调脚本（launch/run/fhci/wifi-prep/net-boot/setdpi）
│       ├── build/                   QEMU 构建脚本（build_msvc.ps1）、msvc-shim、补丁、DPI 清单、T3-lite 脚本
│       ├── deps/                    第三方依赖构建脚本、CMake 端口、交叉编译文件与报告
│       └── arm64/                   ARM64 主线启动脚本与分发包说明
├── guest/
│   ├── gsi-x64/                     x64 GSI 分支构建脚本（patch vendor / initrd / userdata）
│   ├── kernel-x64/                  x64 KernelSU 内核构建脚本、配置、构建记录、KernelSU v3.3.2 源码
│   └── arm64/                       ARM64 guest 镜像/内核构建脚本、配置、验证工具
└── third_party/
    ├── aemu/                        aemu（Android emulator host-common，emu-36-1-release）
    ├── abseil/                      abseil-cpp（头文件/库构建所需源码）
    └── deps/                        glib / pixman / libffi 等第三方依赖源码包及 SOURCES.md
```

## 二、组件与上游基线

| 组件 | 本仓库路径 | 上游基线 | 说明 |
| --- | --- | --- | --- |
| QEMU | `host/qemu/` | QEMU 11.1.90，commit `df41f099cdd016a026b85308fd9cb50a06aba7d4`（gitlab.com/qemu-project/qemu） | MSVC/clang-cl 移植；新增 `hw/misc/p0_*`、`hw/net/virtio-wifi.c`、`goldfish_*` 设备、`include/msvc-posix.h`、WHPX ARM64/多显示/输入/冻结遮罩等改动；`hw/display`、`hw/input`、`ui/`、`target/*/whpx` 等多处修改 |
| gfxstream | `host/gfxstream/` | `0eb17af5d0216fce174aa63abe6098367931a20f`（github.com/google/gfxstream） | Windows WGL 后端、多显示 paint 任务、捕获位图、呈现签名导出等；约 39 个文件修改 |
| p0mgr | `host/p0mgr/` | 自有项目 | Win32/D3D11 管理器；内置第三方 Dear ImGui 1.91.8（MIT） |
| AmHelper | `host/amhelper/` | 自有项目 | `AmHelper.java`，由 `app_process` 以 shell 身份运行 |
| HostIME | `host/hostime/` | 自有项目 | `P0HostIme`、`P0CatalogServer/Service` 等 Android 源码与构建脚本 |
| HostBrowser | `host/hostbrowser/` | 自有项目 | 浏览器内链直通 guest 组件（`com.p0.hostbrowser`，dex-only） |
| HostFiles | `host/hostfiles/` | 自有项目 | 文件共享 SAF DocumentsProvider（`com.p0.hostfiles`，dex-only，经 17007 访问宿主 FileService） |
| p0fsd | `host/p0fsd/` | 自有项目 | 无 libc freestanding C，raw FUSE + 17007 RPC；guest 内以 root 把宿主共享目录挂到 `/data/media/0/<Dir>` |
| KernelSU | `guest/kernel-x64/src/KernelSU-3.3.2/` | KernelSU v3.3.2 | 内核集成源码；内核补丁/配置见 `guest/kernel-x64/` |
| aemu | `third_party/aemu/` | `7e11d40d0aa8ee3cfa8012c5eeaee01e1e765ccd`（emu-36-1-release） | T3-lite 编译 `aemu-host-common.lib` 等静态库 |
| abseil | `third_party/abseil/` | `000dabbd0c985dae5c40eb3a9531d4c8ee3f9d18` | 构建 qemu/gfxstream 所需头文件与库 |
| 第三方依赖源码包 | `third_party/deps/` | glib 2.88.0、pixman 0.46.4、libffi 3.5.2、pcre2 10.46、zlib 1.3.1、libpng 1.6.44、lz4 1.10.0、libxml2 2.9.2 | 详见该目录 `SOURCES.md` |
| 内核上游 | 不随包（脚本自动下载） | x64: kernel/common `b66429556fb8`（android15-6.6）；arm64: kernel/common `d0c43a640eab` | 构建脚本会从 android.googlesource.com 下载并打补丁 |
| GSI / 系统镜像 | 不随包 | x64: AOSP API 36 `default/x86_64`；arm64: `google_apis;arm64-v8a` API 36 r07 | 脚本对其做 vendor/initrd/userdata 改造 |

`patches/` 下提供了相对上游的 diff（不含上游为符号链接的文件，避免 Windows 换行/链接差异导致 diff 失败）以及完整的修改/新增文件清单，便于代码审计。

## 三、构建环境

| 工具 | 版本/参考环境 | 用途 |
| --- | --- | --- |
| Visual Studio | VS 2022/2026 Community，MSVC v14.51，Windows SDK 10.0.26100.0 | MSVC 运行库、`rc.exe`、`mt.exe` |
| LLVM/clang-cl | LLVM 23.1.6（`llvm-msvc/`，x86_64 版本同时用于 x64 和 arm64 交叉编译） | 构建 gfxstream / aemu / QEMU |
| CMake + Ninja | VS 自带（CMake 4.2.x / Ninja 1.13.x） | gfxstream、aemu、第三方依赖 |
| Python | 3.13 + meson 1.12.1 + pkgconf 3.0.11 | QEMU configure / meson、依赖构建 |
| Git for Windows | 需要其 `usr/bin`（bash、sed 等） | QEMU configure |
| WSL2 Ubuntu | Ubuntu clang 21 / LLD 21 / gcc 15 | 编译 Android 内核 |
| JDK 8 + JRE 17 + Android build-tools 30 + platform-34 `android.jar` | 构建工具目录 | 编译 `hostime.apk`、`hostbrowser.apk`、`hostfiles.apk` 与 `p0am.dex` |
| Android Emulator 36.1/37.4.2 官方包 | 官方 emulator 目录 | 提供运行时 DLL 与生成 import libs |

以下构建路径为参考目录布局，实际使用时需要根据本机环境调整脚本中的路径参数。

### 构建顺序

1. **第三方依赖 sysroot**：解压 `third_party/deps/*.tar.*` 到依赖源码目录，运行 `host/scripts/deps/build_deps.ps1`（x64）或 `build_deps_arm64.ps1`（arm64），产出 glib、pixman、libffi、pcre2、zlib、libpng、lz4、libxml2 的 sysroot。
2. **aemu 静态库**：运行 `host/scripts/build/build_t3lite.ps1`，产出 `aemu-host-common.lib`、`aemu-base.lib`、`logging-base.lib` 等。
3. **gfxstream**：使用 clang-cl、Ninja 和 CMake 构建 `host/gfxstream`，设置 `BUILD_STANDALONE=ON`、`CMAKE_BUILD_TYPE=Release`；arm64 需设置 `CMAKE_SYSTEM_PROCESSOR=ARM64` 进行交叉编译。产出 `gfxstream_backend.dll` 及静态库。
4. **QEMU**：将 `host/qemu/` 复制到构建目录，检查并修改 `host/scripts/build/build_msvc.ps1` 中的依赖路径和 import libs 路径，然后运行 `build_msvc.ps1`（ARM64 使用 `-Arch arm64`）。**每次重建 exe 后必须运行 `host/scripts/mainline/setdpi.ps1`** 注入 PerMonitorV2 DPI 清单，否则窗口尺寸和缩放会出现异常。
5. **p0mgr**：在 `host/p0mgr/` 运行 `build.ps1`，默认同时构建 x64 与 arm64，产物在 `bin/`。
6. **AmHelper**：在 `host/amhelper/` 运行 `build-amhelper.ps1`，产出 `p0am.dex`。
7. **HostIME**：在 `host/hostime/` 运行 `build-hostime.ps1`，产出 `hostime.apk`。
8. **HostBrowser**：在 `host/hostbrowser/` 运行 `build-hostbrowser.ps1`，产出 `hostbrowser.apk`（纯 dex、架构无关）。把 APK 放到 `tools/`（发行包根目录或管理器可发现的上级 `tools/`）；p0mgr attach 时会在直通总开关开启的情况下检查组件与默认浏览器角色并按需补齐（APK 缺失不自动安装；x64 种子镜像已预置组件与 BROWSER 角色，如需在种子中预置可执行 `pm install` 与 `cmd role add-role-holder --user 0 android.app.role.BROWSER com.p0.hostbrowser`）。
9. **HostFiles / p0fsd**：在 `host/hostfiles/` 运行 `build-hostfiles.ps1` 产出 `hostfiles.apk`；在 `host/p0fsd/` 运行 `build.ps1` 产出 `p0fsd-x64` / `p0fsd-arm64` 并复制到 `host/p0mgr/bin/<arch>/`（或用 VS 自带 LLVM 的 clang+ld.lld 自行交叉编译）。`hostfiles.apk` 与 `p0fsd-*` 放到管理器可发现的 `tools/`（发行包根目录或管理器旁的上级 `tools/`）；p0mgr attach 时按需自动安装 APK、写 `share.json`、授权 `MANAGE_EXTERNAL_STORAGE`、推送 p0fsd，并仅为启用的预设挂载同目录共享（默认下载目录；需 root，不预置进种子也能用）。
10. **Guest 镜像**：x64 使用 `guest/gsi-x64/` 与 `guest/kernel-x64/` 的脚本生成 GSI、内核、initrd/vendor；arm64 使用 `guest/arm64/` 下的 `build-ksu-kernel-arm64.sh`、`make-vendor-raw36.sh`、`make-gsi-userdata36.sh` 等脚本。
11. **运行**：按实际布局放置 QEMU exe、`libgfxstream_backend.dll`、官方 emulator 依赖、BIOS、镜像与 initrd/vendor，运行 `p0mgr.exe`，或使用 `host/scripts/mainline/launch-36-s3f.ps1` 启动。

## 四、未包含的内容

以下内容不属于源码，需要按各自渠道获取或构建：

- **编译产物**：`qemu-system-x86_64.exe` / `qemu-system-aarch64.exe`、`libgfxstream_backend.dll`、`p0mgr.exe`、`p0am.dex`、`hostime.apk`、`hostbrowser.apk`、`hostfiles.apk`、`p0fsd-x64` / `p0fsd-arm64`、`KernelSU.apk`、`ksud`、guest 内核与各镜像（`system.img`、`vendor*.img`、`initrd*`、`userdata`、`metadata`、`ramdisk` 等）。
- **Android Emulator 官方二进制**：官方 emulator 的运行时 DLL（如 `libandroid-emu-*.dll`、`libabseil_dll.dll`、`liblibprotobuf.dll`、ANGLE/SwiftShader 等），需自行下载官方 Android Emulator 并遵守其许可证与 NOTICE。
- **系统镜像下载**：x64 主线使用 AOSP API 36 `default/x86_64` 镜像；arm64 分支使用 `google_apis;arm64-v8a` API 36 r07 镜像（含 Google 专有组件，**不可再分发**，须用户自行从 Android SDK 获取）。
- **Linux 内核源码**：由构建脚本从 `android.googlesource.com/kernel/common` 下载指定 commit；本仓库只包含配置、补丁逻辑与构建脚本。
- **工具链与 SDK**：Visual Studio / MSVC、Windows SDK、LLVM、Python、JDK、Android SDK/build-tools、WSL 工具链等。

## 五、许可证与合规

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