# T1 Phase 2 报告：解耦 T2，打穿源码级障碍

日期：2026-12-03　依据：`PLAN-phase2.md` + Phase 1 `REPORT.md`
范围：只动 `work\T1\`；未改 mingw 树、共享组件源、`J:\TEMP\opencode\*`。

---

## 0. 结论摘要

- **源码级障碍已基本打穿**：16/16 个在范围内的 QEMU 11 核心 + 移植文件在 clang-cl（MSVC ABI）下 **syntax-only 通过**。
- **补丁量很小**：meson 侧 2 处（Phase 1）+ 命令行 2 项；源码侧 **1 处**（`virtio-goldfish-pipe.cpp` 补第 6 个参数）+ 1 个官方头文件（`sysemu/os-win32-msvc.h`）；其余全部由 **shim/预置头** 解决（6 个头文件）。
- **go/no-go：继续 meson**（源码补丁远低于 ~30 处阈值）。CMake spike 也能编通同一批文件，但 QEMU 11 没有现成 CMakeLists，自建成本高；meson 路线补丁可控。
- **T1↔T2 契约明确**：T2 只需交付 MSVC ABI 的 glib/gio/gmodule/pixman/zlib `.lib` + 头 + `.pc`，T1 即可从 compile-only 进入链接。

---

## 1. T2.1 文档事实修正

`MSVC-PATH-TICKETS/README.md:63` 原写“clang-cl ❌ 未装”。实测已装：
`F:\WorkBuddy\WSArebuild\llvm-msvc\clang+llvm-23.1.6-x86_64-pc-windows-msvc\bin\clang-cl.exe`（+ `lld-link.exe`）。
README 属工单群共享分发文档，按“不越界”原则未擅改，在此记录建议修正；本工单全部按实测路径执行。

---

## 2. T2.2 编译期探测通道（compile-only）

新增 `probe_compile.ps1`（可复跑）：

- 导入 `vcvars64.bat` → `clang-cl -fsyntax-only`（只编不链，绕开 T2 的 `.lib`）。
- include 路径 = `msvc-shim` + A03 头（`build-x64\include\glib-2.0`、`lib\glib-2.0\include`、`include`、`include\pixman-1`）+ `D:\abseil36` + `D:\aemu36\windows\includes` + `D:\gs36\include` + QEMU `include`/`build`/`hw`/`scripts`。
- 生成的文本头（`config-host.h`、`config-poison.h`、`qapi/*`、`trace/*`）从 WSL mingw **build 树**复制（仅文本、ABI 中立，用于语法探测；不链接任何 mingw 产物）。
- `-Broad` 跑 19 个候选；`-RefreshConfigHeaders` 刷新生成头；`-Files` 指定子集。
- 输出 `logs/probe-*.log` + `logs/probe-summary.csv`。

结果（`-Broad`，排除 3 个需 T2/外部库的文件，见 §5）：**16/16 通过（exit 0）**。

| 文件 | 结果 |
|---|---|
| util/osdep.c, util/buffer.c, util/module.c, util/qemu-sockets.c, util/thread-pool.c, util/main-loop.c | ✅ |
| io/channel-socket.c, net/net.c, qapi/qapi-util.c, migration/qemu-file.c, ui/egl-headless.c | ✅ |
| hw/misc/goldfish_pipe.c, hw/misc/virtio-goldfish-pipe.cpp, hw/misc/android_pipe_device.cpp, hw/misc/QemuFileStream.cpp | ✅ |
| hw/display/goldfish_fb.c | ✅ |

---

## 3. T2.3 POSIX shim（osdep.h 面）

`msvc-shim\` 从 3 个头扩到 6 个（**只做声明级 shim，不实现**）：

| 文件 | 作用 |
|---|---|
| `unistd.h` | `ssize_t/mode_t/pid_t/uid_t/gid_t` + read/write/close/access/unlink/getpid 映射；`pid_t` 用 `_AEMU_SYS_TYPES_H_` 守卫避免与 aemu 冲突 |
| `sys/time.h` | 直接 `#include <winsock2.h>` 复用 SDK 的 `struct timeval`，避免重定义 |
| `getopt.h` | `getopt_long` 声明 |
| `sys/ioctl.h` | `ioctl` 声明 |
| `clangcl-prelude.h` | 预置头：`asm→__asm__`、`typeof→__typeof__`；C++ 补 `<optional>/<string_view>`；先包含 `winsock2.h`（`_WINSOCKAPI_` 阻止 `winsock.h` 冲突）；`#undef PAUSED`（Windows 宏与 QAPI `JOB_STATUS_PAUSED` 冲突） |
| `VERSION` | 空文件。Windows 大小写不敏感，absl 的 `<VERSION>` 会误命中 QEMU 根目录的 `VERSION`（内容 `11.1.90`）；把 shim 目录放在 include 最前，用空 VERSION 遮蔽 |

> 说明：`osdep.h` 本身**未改**。用 `-FI msvc-shim\clangcl-prelude.h` 预置 + shim 目录优先，避免了在共享源里加 `#ifdef _MSC_VER`。若后续要正式化，可把 prelude 内容并入 `qemu_osdep.h` 的 `_MSC_VER` 分支。

---

## 4. T2.4 源码补丁迭代（错误分类清单）

按探测顺序记录的**源码级**障碍与处理：

| # | 类别 | 报错（文件:行） | 处理 |
|---|---|---|---|
| 1 | POSIX 头缺失 | `include/qemu/osdep.h:121,126,128` → `unistd.h/getopt.h/sys/time.h` | shim（§3） |
| 2 | POSIX 类型 | `osdep.h:653 mode_t`、`:792 pid_t` | shim typedef |
| 3 | 生成头缺失 | `qapi/qapi-*.h`、`trace/trace-*.h`、`config-poison.h` | 从 WSL build 树复制文本头 |
| 4 | GCC 关键字 | `include/qemu/host-utils.h:860 asm(...)`、`processor.h:11`、`atomic.h:21/36` | prelude `asm→__asm__` |
| 5 | `typeof` | `include/qemu/compiler.h:366/367 __builtin_types_compatible_p(typeof(...))` | prelude `typeof→__typeof__` |
| 6 | C++ std 传递依赖 | `aemu/base/ManagedDescriptor.hpp:83 std::optional`、`logging/Log.h:374 std::string_view` | prelude 补 `<optional>/<string_view>` + `/std:c++latest` |
| 7 | Windows min/max 宏 | `aemu/base/AlignedBuf.h:91/99/108/122 std::min/max` | `/DNOMINMAX`（官方 toolchain 同款） |
| 8 | 大小写不敏感 include | `absl/base/config.h:81 <VERSION>` 命中 QEMU `VERSION` | shim 空 `VERSION` 遮蔽 |
| 9 | winsock 冲突 | `QemuFileStream.cpp` → `ws2def.h` 与 `winsock.h` 重定义 `sockaddr` | prelude 先 `#include <winsock2.h>` |
| 10 | Windows 宏冲突 | `build/qapi/qapi-types-job.h:40 JOB_STATUS_PAUSED` | prelude `#undef PAUSED` |
| 11 | 官方 MSVC 头缺失 | `hw/misc/DmaMap.cpp:16 sysemu/os-win32-msvc.h` | 从 emufork 拷入（见 §4.1） |
| 12 | API 漂移 | `hw/misc/virtio-goldfish-pipe.cpp:1028` create_color_buffer_with_handle 少 1 参 | 补 `false`（见 patches/0003） |
| 13 | target 构建宏 | `acpi-build.c` 的 `CONFIG_TARGET/CONFIG_DEVICES/TARGET_LONG_BITS` 未定义、`exec/poison.h` 投毒 | 探测侧 `-DCOMPILING_PER_TARGET` + `build-target-probe\target-prelude.h`（meson 构建时由 build.ninja 提供，非源码补丁） |
| 14 | 依赖库头缺失（T2/外部） | `block/file-posix.c` 需 glib 符号 + POSIX `pread/O_DIRECT`；`virtio-gpu-rutabaga.c` 需 `rutabaga_gfx_ffi.h`；`DmaMap.cpp` 需 `android/utils/file_io.h` | 标“依赖 T2/外部”，不在本阶段强推（§5） |

**源码补丁总计：1 处**（#12）。其余为 shim/预置头/生成头/构建宏。

### 4.1 新增文件 `include/sysemu/os-win32-msvc.h`
从 `output\emufork\qemu\include\sysemu\os-win32-msvc.h` 原样拷入（官方 MSVC 声明层：`ssize_t/mode_t/pid_t`、`MAP_FAILED`、`PATH_MAX`、`strcasecmp`、S_I* 等）。`DmaMap.cpp` 已 `#include` 它，说明移植时预留了 MSVC 分支但漏带该头。

---

## 5. T2.5 T1↔T2 接口契约

T1 需要 T2 交付（MSVC ABI，静态库 + 头 + pkg-config）：

| 包 | 版本（deps-src\SOURCES.md） | 需要产物 |
|---|---|---|
| glib-2.0 / gio-2.0 / gmodule-2.0 | 2.88 | `glib-2.0.lib` 等 + 头 + `glib-2.0.pc`/`gio-2.0.pc`/`gmodule-2.0.pc` |
| pixman-1 | 0.34（官方 emu-36-1 pin） | `pixman-1.lib` + 头 + `pixman-1.pc`（autotools 包，需 CMake 化或换 meson 版） |
| zlib | 1.3.1 | `zlib.lib` + 头 + `zlib.pc` |

交付后 T1 只需 `set(PKG_CONFIG_PATH ...)` 或 `-Dc_args` 指过去，meson setup 即可越过 `meson.build:1069`，进入完整编译/链接（Phase 3）。

**明确不做的**：本阶段不链 `.lib`、不出 `qemu-system-x86_64.exe`。

---

## 6. T2.6 meson vs CMake 决策 spike + go/no-go

`cmake-spike\`（`CMakeLists.txt` + `build_spike.cmd`）：用官方 `toolchain-windows_msvc-x86_64.cmake` 的 flags（`/MD /utf-8 /permissive- /Zc:__cplusplus /EHsc`、`NOMINMAX`、`_WIN32_WINNT=0x0601`、`/NODEFAULTLIB:LIBCMT /OPT:REF /OPT:ICF /MANIFEST:NO`）+ 同一 prelude，编 `util/osdep.c`、`util/buffer.c`、`util/module.c`、`hw/misc/goldfish_pipe.c`、`hw/display/goldfish_fb.c`：

- **结果：配置 0、编译 0、链接 0**，产出 `cmake-spike\build\qemu_spike_core.lib`（仅 3 条无害 warning：`open` deprecated、enum forward-reference 扩展）。
- 证据：`logs/cmake-spike.log`。

**对比**：CMake 与 meson 走的是同一套 shim/源码；差别只在构建系统。QEMU 11 **没有** CMakeLists（官方 emufork 是 QEMU 2.12 + 自建 CMake），转 CMake 需自建整个构建图。

### go/no-go：**继续 meson**
- 源码补丁 1 处（+1 官方头），meson 补丁 2 处（Phase 1），远低于 ~30 处阈值。
- CMake spike 证明“clang-cl 能编 QEMU 11 核心”，但自建 CMake 构建图成本 > meson 补丁成本。
- 建议：T2 就绪后沿 meson 推进 Phase 3；CMake 作为备选（若 meson 后续补丁失控再切换）。

---

## 7. 复跑

```powershell
cd F:\WorkBuddy\WSArebuild\MSVC-PATH-TICKETS\work\T1
powershell -ExecutionPolicy Bypass -File probe_compile.ps1 -Broad -RefreshConfigHeaders
powershell -ExecutionPolicy Bypass -File probe_compile.ps1 -Files util/osdep.c hw/misc/goldfish_pipe.c
cmd /c cmake-spike\build_spike.cmd
```

---

## 8. 交付物

```
work/T1/
├─ probe_compile.ps1               可复跑 compile-only 探测（-Broad/-RefreshConfigHeaders/-Files）
├─ REPORT-phase2.md                本报告
├─ msvc-shim/                      6 个声明级 shim（unistd/sys/time/getopt/sys/ioctl/clangcl-prelude/VERSION）
├─ build-target-probe/             target 构建宏探测用（config-poison/config-target/config-devices/target-prelude）
├─ patches/
│  ├─ 0001-meson-clang-cl.patch            (Phase 1)
│  ├─ 0002-qdev-typename-rename-...patch   (Phase 1)
│  └─ 0003-virtio-goldfish-pipe-linear-arg.patch (Phase 2)
├─ cmake-spike/                    CMake + 官方 flags spike（CMakeLists.txt, build_spike.cmd, build/qemu_spike_core.lib）
├─ logs/
│  ├─ probe-*.log (16 个通过 + 3 个 T2/外部) / probe-summary.csv
│  └─ cmake-spike.log
└─ qemu-src-msvc/                  拷贝树 + 补丁（新增 include/sysemu/os-win32-msvc.h）
```

---

## 9. 验收对照

1. **源码级错误分类清单**：§4 表（14 类，含 POSIX/attribute/typeof/宏冲突/API 漂移/生成头）。
2. **msvc-shim 覆盖 osdep.h POSIX 面**：✅，探测不再因缺头停（`util/osdep.c` 等 16 文件通过）。
3. **go/no-go**：✅ 继续 meson，附补丁量（源码 1 + meson 2）与 CMake spike 证据。
4. **T1↔T2 契约**：✅ §5，T2 就绪后可一把推进。

---

## 10. 下一步（Phase 3 预备）

1. T2 交付 glib/pixman/zlib 的 MSVC `.lib`+`.pc` → 设 `PKG_CONFIG_PATH` 复跑 `build_msvc.ps1`。
2. 解除 `-Broad` 的 3 个排除项：pixman/rutabaga 就绪后编 `virtio-gpu-rutabaga.c`；glib 符号就绪后处理 `block/file-posix.c` 的 POSIX 面（`pread/O_DIRECT/fstat` 需 shim 或条件编译）；补 `android/utils/file_io.h`（aemu 源）。
3. 把 `clangcl-prelude.h` 正式化进 `osdep.h` 的 `_MSC_VER` 分支（减少 `-FI` 依赖）。
4. 链接迭代：预计先是 android-emu/glue 符号，再是缺失的 `__builtin_*`/内联汇编实现。