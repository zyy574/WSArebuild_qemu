# T1 报告：clang-cl 构建 QEMU 11 可行性验证

日期：2026-12-03　工单：`MSVC-PATH-TICKETS/T1-clang-cl-qemu-build.md`
工作目录：`MSVC-PATH-TICKETS/work/T1/`（所有改动/产物均在此，未改动 mingw 树、共享组件源、`J:\TEMP\opencode\*`）

---

## 1. 结论（直接回答验收标准）

**能 / 不能 / 能但需 N 处补丁 → 部分通：“clang-cl 可以驱动 QEMU 11 的 meson 配置前端，但不能在当前环境产出 `qemu-system-x86_64.exe`”。**

- clang-cl 编译器本身**可用**：MSVC ABI 的 `clang-cl.exe` + `lld-link.exe` 能编译、链接并运行普通 C 程序（`logs/toolchain-smoke.log`，`TEST_OK`）。
- QEMU 11 源在打 **2 处 meson 补丁 + 2 项命令行选项** 后，可用 clang-cl 走完编译器探测、flag 探测、`configure`、大部分依赖探测。
- **阻塞点不在 C shim**，而在：
  1. **第三方依赖（T2）**：`glib-2.0` 等没有 MSVC ABI 版本，meson 在 `meson.build:1069` 停止；
  2. **QEMU 核心源码的 POSIX 头依赖**：`include/qemu/osdep.h:121,126,128` 无条件 `#include <unistd.h>/<getopt.h>/<sys/time.h>`，MSVC 不提供；即便绕过 glib，也还需要一套 POSIX shim（现有 C shim 不足以覆盖）。

对“全套 MSVC 路线是否可行”的直接判断：
> **技术路径未被证伪，但成本明显高于预期。** clang-cl 能接管编译器层；真正的成本在 (a) 依赖必须用 MSVC ABI 自编（T2），(b) QEMU 核心头里有大量 POSIX 假设需要 shim，(c) 官方 emu 是靠**完全绕开 meson**（CMake + clang-cl 工具链）实现 MSVC 构建的，而不是给 QEMU 11 的 meson 打补丁。若路线选型，建议优先评估官方式 CMake 方案或继续 mingw 路线，并把 T1 结论作为“meson 侧需持续投入”的证据。

**未产出目标产物**：`build\qemu-system-x86_64.exe` 不存在（meson setup 未走完，ninja 无法启动）。

---

## 2. 环境与关键发现

| 项 | 实际状态 | 说明 |
|---|---|---|
| clang-cl | ✅ 已装 | `F:\WorkBuddy\WSArebuild\llvm-msvc\clang+llvm-23.1.6-x86_64-pc-windows-msvc\bin\clang-cl.exe`（LLVM 23.1.6，target `x86_64-pc-windows-msvc`），同目录有 `lld-link.exe`。**与 README.md:63 写的“clang-cl 未装”不符**，本工单按实测路径执行。 |
| MSVC / SDK | ✅ | VS 18 Community `14.51.36231` + Windows SDK `10.0.26100.0`；`vcvars64.bat` 可导入 INCLUDE/LIB。 |
| meson / ninja | ✅ | Windows Python 3.13 用 pip 装 `meson 1.12.1` + `ninja 1.13.2`（脚本里只用 python 模块调用，不改系统 PATH 之外的东西）。 |
| QEMU 源 | 11.1.90 | 从 `F:\WorkBuddy\WSArebuild\qemu-src` **只读拷贝**到 `qemu-src-msvc\`，并删掉拷贝里的 `build\`（避免 mingw 产物混入）；额外带入 WSL 树独有的 `qdev.h` 补丁。 |
| 依赖 glib/pixman/zlib | ❌ | 本机没有任何 MSVC ABI 的 glib；`deps-src\` 只有源码 tar 包，属 T2 范围。 |

---

## 3. 失败链与证据（逐步记录“第一步卡在哪”）

| # | 步骤 | 结果 | 证据日志 |
|---|---|---|---|
| 1 | 直接 `meson setup build` | `meson.build:32` 读取 `build/config-host.mak` 失败。QEMU 需要先用 `configure` 生成它。 | `logs/meson-setup-01.log` |
| 2 | `configure --cc=clang-cl --cxx=clang-cl` | `configure` 跑完编译器探测，但它在 Windows Python venv 里找 `pyvenv/bin/meson`；Windows venv 是 `Scripts/`，报 `line 970: cd: pyvenv/bin: No such file` → `meson setup failed`。规避：加 `--skip-meson`，由脚本自己调用 meson。 | `logs/configure-01.log` |
| 3 | `configure --skip-meson` | ✅ 成功，产出 `config-host.mak` + `config-meson.cross`（`c = ['clang-cl','-m64']`）。 | `logs/configure-02.log` |
| 4 | `meson setup`（未打补丁时） | C++ 语言探测失败（`cpp_std=gnu++23` 不被 clang-cl 接受），随后 `meson.build:351` 报 `You either need GCC v10.4 or Clang v10.0`。根因：meson 报的编译器 id 是 **`clang-cl`**，QEMU 只认 `gcc`/`clang`。 | `logs/meson-setup-02.log` |
| 5 | 打补丁 + `-Dcpp_std=c++23 -Dwerror=false` | 编译器/链接器探测全过（`clang-cl 23.1.6` / `lld-link`），flag 探测全过，Windows 系统库（pathcch/synchronization/ws2_32/winmm）与 MIDL/RC 探测通过。 | `logs/meson-setup-03.log`、`logs/meson-setup.log` |
| 6 | 同上，继续 | `Did not find pkg-config` → `glib-2.0 found: NO` → `meson.build:1069: ERROR: Dependency lookup for glib-2.0 ... Pkg-config ... not found`。**T2 依赖边界**。 | `logs/meson-setup-03.log:尾部` |
| 7 | 直接 clang-cl 编译 `hw/misc/goldfish_pipe.c` | 依次撞上 `config-poison.h`（meson 生成物，已用空 stub 验证）、`unistd.h`（QEMU `osdep.h` 无条件 include）、`glib.h`（缺依赖）。补了最小 POSIX shim 后仍停在 `glib.h`。 | `logs/clangcl-probe-compile.log`、`-02.log`、`-03.log` |

补充证据：最小 meson 工程确认 meson 1.12 原生识别 `clang-cl`/`lld-link`（`scratch/probe_meson.cmd`）；`scratch/probe/buildcpp` 的报错明确列出 clang-cl 支持的 std 集合不含 `gnu++23`。

---

## 4. 补丁清单（均已落在拷贝树，可用脚本幂等重放）

| 文件 | 位置 | 改动 | 原因 |
|---|---|---|---|
| `qemu-src-msvc/meson.build` | :337 | `compiler.get_id() == 'clang'` → `in ['clang','clang-cl']` | meson 对 clang-cl 报的 id 是 `clang-cl`，QEMU 编译器门槛不认。见 `patches/0001-meson-clang-cl.patch`。 |
| `qemu-src-msvc/meson.build` | :382-384 | 链接器白名单加入 `lld-link`（并保留 `clang-cl` id） | 原逻辑要求 windows+clang 必须用 `ld.lld`，与 MSVC ABI 的 `lld-link` 冲突。同上 patch。 |
| 命令行 | meson setup | `-Dcpp_std=c++23` | QEMU 默认 `gnu++23` 不被 clang-cl 接受（clang-cl 只支持 `c++23`/`vc++23`）。 |
| 命令行 | meson setup | `-Dwerror=false` | `configure` 对 `.git`+windows 强制 `werror=true`；clang-cl 对 GCC 风格 warning 的输出不同，先关掉。 |
| `qemu-src-msvc/include/hw/core/qdev.h` | :854-855 | 形参 `typename` → `typename_` | 从 WSL mingw 树带入的既有移植补丁；clang-cl 以 C++ 解析该头时 `typename` 是保留字。见 `patches/0002-qdev-typename-rename-from-wsl-tree.patch`。 |
| `msvc-shim/{unistd.h,getopt.h,sys/time.h}` | 新增 | 最小 POSIX 声明 shim | 仅用于直接编译探测，证明 QEMU 核心头在 MSVC 下缺 POSIX 面；**不是可用的完整 shim**。 |

> 说明：这些是本地可行性实验补丁，不用于上游提交；已阅读源树 `AGENTS.md` / `docs/devel/code-provenance.rst` 的 AI 内容政策，本工单工作全部属于其中允许的“local experiments / debugging / static analysis”。

---

## 5. C shim 是否仍需要 / 根因归类

- **C shim（现有的 `goldfish_pipe_shim.h` 等）**：仍需要，但**不是第一阻塞**。clang-cl 走到源码编译前就被 glib 挡住；从探测结果看，QEMU 核心 `osdep.h` 的 POSIX include 才是 MSVC ABI 下的首个源码级障碍。
- **meson 侧**：2 处补丁即可让 stock QEMU 11 接受 clang-cl；没有发现需要“patched meson 二进制”的迹象。
- **QEMU 源码侧**：`osdep.h` 无条件包含 POSIX 头；`meson.build:2171` 探测 `<unistd.h>`；`:3208` 探测 `__mingw_setjmp` 且对 aarch64 硬报错。这些都要补 shim/条件编译。
- **依赖侧**：glib/pixman/zlib 必须有 MSVC ABI 版本（T2）；pixman 0.34 还是 autotools 包，在 MSVC 上尤其麻烦。

---

## 6. 官方是怎么绕过这个的（反驳工单背景里的假设）

工单背景写“官方靠 patched meson 才让 QEMU 走 clang-cl”。在本工作区**找不到依据**：

- `F:\WorkBuddy\WSArebuild\output\emufork\qemu\android\build\cmake\toolchain-windows_msvc-x86_64.cmake` 明确写：
  - `message(STATUS "Configuring native windows build using clang-cl: ${CLANG_VER}")`
  - `set(CLANG_CL ${CLANG_DIR}/bin/clang-cl.exe)`；`# clang-cl acts as a cl.exe drop replacement.`
  - `set(CMAKE_LINKER "${CLANG_DIR}/bin/lld-link.exe" CACHE STRING "" FORCE)`
  - `/IGNORE:4099 /DEBUG /NODEFAULTLIB:LIBCMT /OPT:REF /OPT:ICF`、`/MANIFEST:NO`
- emufork 的 QEMU 是 `QEMU_VERSION = 2.12.0`，入口是 `CMakeLists.txt`（`project(Android-Emulator)`），整个 emufork 树内**没有任何 meson.build / meson.py / meson 补丁**。
- 因此官方的做法是**不用 QEMU 上游的 meson 构建系统**，直接用 CMake + clang-cl 工具链编译 QEMU 2.12 的裁剪源码。这对 QEMU 11 的启示：若走 MSVC，跟官方对齐的最佳路径也是自建 CMake 工程，而不是修补 QEMU 11 的 meson。

---

## 7. 复跑方法

```powershell
cd F:\WorkBuddy\WSArebuild\MSVC-PATH-TICKETS\work\T1
powershell -ExecutionPolicy Bypass -File build_msvc.ps1            # 常规复跑
powershell -ExecutionPolicy Bypass -File build_msvc.ps1 -Fresh     # 从上游源重新拷贝（会清掉本目录 build）
powershell -ExecutionPolicy Bypass -File build_msvc.ps1 -Arch arm64 # 需另装 arm64 VS/LLVM，会明确报错
```

脚本做：导入 vcvars 环境 → 幂等打 meson 补丁 → `configure --skip-meson` → `meson setup ... -Dcpp_std=c++23 -Dwerror=false` → 若 `build.ninja` 存在则 `ninja`。日志写在 `logs/configure.log`、`logs/meson-setup.log`、`logs/ninja.log`。
当前预期结果：前两步成功，meson setup 以 code 1 结束在 glib-2.0（T2）。

**ARM64 平移**：脚本用 `-Arch arm64` 参数化 vcvars 和 LLVM 路径；meson 补丁与 arch 无关。但 `configure` 里 `:1233` 明写 Windows 只支持 gnu/gnullvm 的 rust triple，且 `:3208` 对 aarch64 的 mingw setjmp 探测硬报错——arm64 需在这些点上补条件分支；当前机器未装 arm64 LLVM，脚本会直接提示缺失。

---

## 8. 交付物清单

```
work/T1/
├─ build_msvc.ps1                 可复跑构建脚本
├─ REPORT.md                     本报告
├─ patches/
│  ├─ 0001-meson-clang-cl.patch
│  └─ 0002-qdev-typename-rename-from-wsl-tree.patch
├─ logs/
│  ├─ toolchain-smoke.log         clang-cl+MSVC CRT 冒烟（TEST_OK）
│  ├─ meson-setup-01.log          首次直接 setup：缺 config-host.mak
│  ├─ configure-01.log            configure 找 pyvenv/bin/meson 失败
│  ├─ configure-02.log            --skip-meson 成功
│  ├─ meson-setup-02.log          编译器 id / cpp_std 失败
│  ├─ meson-setup-03.log          glib-2.0 缺失（最终停止点）
│  ├─ meson-setup.log             脚本复跑输出（同上）
│  ├─ configure.log               脚本复跑输出
│  └─ clangcl-probe-compile*.log  直接编译探测（POSIX shim → glib）
├─ msvc-shim/                     最小 POSIX 声明 shim（仅探测用）
├─ scratch/                       工具链/probe 脚本（可删）
└─ qemu-src-msvc/                 QEMU 11.1.90 只读拷贝 + 上述补丁
```

---

## 9. 下一步建议（按优先级）

1. **T2**：用 clang-cl 自编 glib-2.88 + libffi + pcre2 + pixman + zlib（本机 `deps-src\` 有 tar 包），生成 MSVC ABI 的 `.lib` + `.pc`，再复跑本脚本。注意 pixman 0.34 是 autotools 包，可能需要换用 meson 版本或单独 CMake 化。
2. 在 `msvc-shim\` 上补齐 QEMU 11 的 POSIX 面（`unistd.h/getopt.h/sys/time.h/sys/mman.h/poll.h/...` 及 `qemu_osdep.h` 的条件分支），并验证 `config-host.h` 生成。
3. 复跑后逐个记录编译错误（预计集中在 GCC 风格 attribute、`__attribute__((visibility))`、可变长数组、`typeof`、内联汇编/TGI），继续补丁迭代。
4. 并行让 T3 用官方 emufork 的 clang-cl/CMake 工具链文件做原型，与 meson 路线对比成本；本工单证据支持“官方路线不依赖 QEMU meson”。
5. 若最终仍走 mingw，把本报告作为“MSVC 路线需 N 处 meson 补丁 + 完整 POSIX shim + T2 依赖”的成本依据。
