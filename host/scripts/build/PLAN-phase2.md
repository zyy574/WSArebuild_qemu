# T1 Phase 2 计划：解耦 T2，先打穿源码级障碍

> 依据：`REPORT.md`（Phase 1）+ 实测环境。本计划只动 `work\T1\`，不碰 mingw 树/共享源/`J:\TEMP\opencode\*`。

## Phase 1 结论回顾（决定 Phase 2 方向）
- clang-cl **可用**：`F:\WorkBuddy\WSArebuild\llvm-msvc\clang+llvm-23.1.6-x86_64-pc-windows-msvc\bin\clang-cl.exe`（+ `lld-link.exe`）。
- meson 经 **2 处补丁 + 2 项选项**（`-Dcpp_std=c++23 -Dwerror=false`）后能完成编译器/flag/系统库探测。
- **两个阻塞**：① `glib-2.0` 无 MSVC ABI 版（meson.build:1069，属 **T2**）；② QEMU `include/qemu/osdep.h` 无条件 POSIX 头（MSVC 不提供，现有 C shim 不够）。
- 官方**不用 meson**（emufork 是 CMake + clang-cl 编 QEMU 2.12），meson 路线成本存疑。

## Phase 2 目标（关键：不等 T2 也能推进）
利用 **A03 的 glib 头（`A03\build-x64\include\glib-2.0`，头是 ABI 中立，可编译期用）** + `msvc-shim`，做 **compile-only 探测**，把 QEMU 11 核心源的**源码级**障碍一次性摸清并补 shim；产出"下一批错误清单"与 go/no-go 决策，为 T2 就绪后一把过做准备。

## 任务清单

### T2.1 修正分发文档事实错误（5 分钟）
- `README.md:63` 写"clang-cl 未装"是错的。改为：clang-cl 已装于 `F:\WorkBuddy\WSArebuild\llvm-msvc\clang+llvm-23.1.6-x86_64-pc-windows-msvc\bin\`，自研 CMake 与 meson 路线均可用。

### T2.2 编译期探测通道（compile-only，核心）
- 写 `probe_compile.ps1`：导入 vcvars → `clang-cl -c / -fsyntax-only`，include 路径 = `msvc-shim` + `A03\build-x64\include\glib-2.0` + QEMU `include` + `build`（config-host.h）。
- 先探 `util\osdep.c`、`hw\misc\goldfish_pipe.c`、`hw\misc\virtio-goldfish-pipe.cpp`（C++ 单独用 clang-cl `-TP`）。
- 目的：**只编不链**，绕开 T2 的 `.lib`，surface 下一批源码错误（POSIX 面、attribute、typeof、VLA、内联汇编、TGI）。
- 产出 `logs/probe-*.log` + 错误分类清单。

### T2.3 补齐 POSIX shim（osdep.h 面）
- 把 `msvc-shim\` 从 3 个头（unistd/getopt/sys/time）扩到 osdep.h 需要的面：`sys/mman.h`、`poll.h`、`sys/socket.h`、`sys/stat.h`、`fcntl.h`、`netinet/in.h`、`arpa/inet.h`、`pthread.h`（或映射到 Win32）、`dlfcn.h`、`sys/uio.h`、`sys/ioctl.h`、`termios.h` 等——按探测实际报错逐个补。
- 参考 `A03\shim\sys\ioccom.h` 与 mingw 等价头；**只做声明级 shim**，不实现。
- 在 `qemu_osdep.h`/`osdep.h` 加条件分支（`#ifdef _MSC_VER`）指向 shim。

### T2.4 源码补丁迭代
- 逐个修：GCC `__attribute__((visibility/format/...))`、`typeof`、`__typeof`、`[static]`/VLA、内联 asm、`__builtin_*`、TGI（tinygl）。
- 每个补丁落 `patches\000N-*.patch`，REPORT 记录文件:行 + 原因。

### T2.5 T1↔T2 接口契约（写进 REPORT）
明确 T1 需要 T2 交付：
- `glib-2.0` / `gio-2.0` / `gmodule-2.0` / `pixman-1` / `zlib` 的 **MSVC ABI `.lib` + 头 + `.pc`**（pkg-config 文件）。
- 版本：glib 2.88 / pixman 0.34 / zlib 1.3.1（见 `deps-src\SOURCES.md`）。
- 交付后 T1 只需把 `PKG_CONFIG_PATH` 指过去，meson setup 即可越过 1069 继续。

### T2.6 meson vs CMake 决策 spike + go/no-go
- 用官方 `toolchain-windows_msvc-x86_64.cmake` 的 flags 做一个**最小 CMake 工程**编 QEMU 11 的 1–2 个核心文件（如 `util/osdep.c`），对比 meson 路线的补丁量。
- 产出 **go/no-go**：继续 meson（补丁可控）还是转 CMake（对齐官方，但 QEMU 11 无现成 CMakeLists，需自建）。
- 依据 Phase 1 证据（官方不用 meson），**倾向**：若 T2.2–T2.4 的源码补丁 < ~30 处则继续 meson；否则转 CMake 自建。

## 交付物
```
work/T1/
  probe_compile.ps1        可复跑 compile-only 探测
  msvc-shim/               扩充后的 POSIX 声明 shim
  patches/000N-*.patch     源码补丁
  logs/probe-*.log         探测日志
  REPORT-phase2.md         错误分类清单 + T1↔T2 契约 + go/no-go
```

## 验收标准
1. 一份 **QEMU 11 核心源在 clang-cl 下的源码级错误分类清单**（POSIX/attribute/typeof/VLA/asm/…）。
2. `msvc-shim` 能覆盖 osdep.h 的 POSIX 面（探测不再因缺头停）。
3. 明确的 **go/no-go**（meson 继续 / 转 CMake），附补丁量证据。
4. T1↔T2 接口契约清晰，T2 就绪后可一把推进。

## 不做什么
- 不链 `.lib`、不出 `qemu-system-x86_64.exe`（那是 T2 就绪后 Phase 3）。
- 不改 mingw 树/共享源/`J:\TEMP\opencode\*`。
- 不在本阶段跑 arm64（arm64 LLVM 未装，脚本会明确报错）。