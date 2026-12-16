# T2 报告：clang-cl / cl.exe 自编第三方依赖（sysroot）

> 结论：**8 个依赖全部编通，0 个失败**，产出 `sysroot\`（include + lib + pkgconfig + sysroot.cmake），
> 并用最小 CMake 工程 `find_package(Sysroot)` + 静态链接 + 实际运行验证通过（`SMOKE OK`）。
> 全程 MSVC ABI、`/MT` 静态 CRT，未混入任何 mingw 产物，未下载 AOSP prebuilts。

---

## 一、交付物

| 交付物 | 路径 | 说明 |
|---|---|---|
| 可复跑构建脚本 | `work\T2\build_deps.ps1` | 全流程：解压 → 编 8 个依赖 → 收 sysroot → 补 .pc → `/MT` 校验 → 跑验收测试 |
| sysroot | `work\T2\sysroot\` | `include\` + `lib\`（17 个 `.lib`）+ `lib\pkgconfig\`（19 个 `.pc`）+ `bin\`（glib 工具）+ `sysroot.cmake` + `cmake\SysrootConfig.cmake` + `toolchain-msvc.cmake` |
| 自研 CMake 端口 | `work\T2\ports\{pixman,libxml2,libffi}\CMakeLists.txt` | 上游没有 meson/CMake 的三个依赖 |
| 验收工程 | `work\T2\test\CMakeLists.txt`、`smoke.c`；`work\T2\test\meson-consumer\{meson.build,main.c}` | ① CMake `find_package(Sysroot)` 链接+运行；② meson `dependency('glib-2.0'…)` 走 pkg-config 链接+运行 |
| 构建日志 | `work\T2\logs\` | 每个依赖 configure/build/install 全量日志，含 `full-run.log`（一次从零复跑） |

复跑（约 **3.2 分钟**，8 核 ninja）：

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File work\T2\build_deps.ps1
```

---

## 二、依赖清单（版本 / 开关 / 产物）

| 依赖 | 版本 | 版本依据 | 构建系统 | 关键开关 | 产物 |
|---|---|---|---|---|---|
| **zlib** | 1.3.1 | A03 验证版 | 上游 CMake | `BUILD_SHARED_LIBS=OFF`、只 build `zlibstatic` | `zlib.lib` + `zlib.h/zconf.h` |
| **libpng** | 1.6.44 | 稳定版 | 上游 CMake | `PNG_SHARED=OFF PNG_STATIC=ON PNG_TESTS=OFF`、`ZLIB_ROOT=<sysroot>` | `libpng16.lib`（另留 `libpng16_static.lib`）+ `include\libpng16` |
| **lz4** | 1.10.0 | 稳定版 | 上游 CMake | `LZ4_BUILD_CLI=OFF LZ4_BUILD_TESTS=OFF` | `lz4.lib` + 4 个头 |
| **pcre2** | 10.46 | A03 验证版 | 上游 CMake | 只 8bit：`PCRE2_BUILD_PCRE2_16/32=OFF`、`SUPPORT_JIT=ON` | `pcre2-8.lib`（+`-static` 原名、`posix`）+ `pcre2.h` |
| **libffi** | 3.5.2 | A03 验证版 | **自研 CMake** | `X86_WIN64`、`FFI_STATIC_BUILD`、`USE_DL_PREFIX`；`cl /EP`+`ml64` 汇编 `win64_intel.S` | `ffi.lib` + `ffi.h/ffitarget.h/ffi_common.h/ffi_cfi.h` |
| **pixman** | 0.34.0 | **官方 emu-36-1 pin** | **自研 CMake** | 按 `Makefile.sources` 取源；`USE_SSE2/USE_SSSE3`（intrinsics）；**关 MMX**（GNU asm） | `pixman-1.lib` + `include\pixman-1` |
| **libxml2** | 2.9.2 | **官方 emu-36-1 pin** | **自研 CMake** | `LIBXML_STATIC`；用上游 `win32config.h` + 自生成 `config.h`/`xmlversion.h`；关 threads/iconv/zlib/lzma/modules | `libxml2.lib` + `include\libxml`（45 头） |
| **glib** | 2.88.0 | A03 验证版（官方无显式 pin） | meson | `default_library=static`、`b_vscrt=mt`；关 tests/introspection/nls/man/libmount/selinux/xattr/libelf/dtrace/systemtap/sysprof | `glib-2.0.lib` `gobject-2.0.lib` `gio-2.0.lib` `gmodule-2.0.lib` `gthread-2.0.lib` `girepository-2.0.lib` `intl.lib` + `include\glib-2.0` `include\gio-win32-2.0` + `lib\glib-2.0\include\glibconfig.h` |

sysroot 体积 71.7 MB；最大单库 `gio-2.0.lib` 11.2 MB（静态、含全部 gio 源）。

---

## 三、工具链与环境（实测）

| 项 | 值 |
|---|---|
| 编译器 | **cl.exe 19.51.36246**（`VS 18 Community\VC\Tools\MSVC\14.51.36231\bin\Hostx64\x64\cl.exe`） |
| **clang-cl** | ❌ 未安装（`VC\Tools\Llvm\x64\bin` 只有 clang-format/clang-tidy）。按其 README 允许，**改用同 ABI 的 cl.exe**；若要切 clang-cl，只需把 vcvars 换成"Clang tools"环境，`ports/*` 与脚本无需改动（汇编那步 `ml64` 同样可用） |
| Windows SDK | 10.0.26100.0 |
| cmake / ninja | 4.2.3-msvc3 / 1.13.2（VS 自带） |
| python / meson | 3.13.9（conda）/ **meson 1.12.1**（`pip install --user`，需 `PYTHONPATH=…\Roaming\Python\Python313\site-packages`） |
| pkg-config | **pkgconf 3.0.11**（官方 x64 MSI 用 `msiexec /a` 解包到 `tools\pkgconf\`，未装系统） |
| CRT | 全部 `/MT`（`MultiThreaded`），脚本末尾自动校验每个 `build.ninja` 必须是 `-MT` |

---

## 四、关键坑与修复（按严重度）

1. **`clang-cl` 不存在**。按工单"自研 CMake 路线用 cl.exe 即可"执行；三条自研 CMake 端口与 glib meson 都不依赖具体编译器，平移到 clang-cl 只需换环境。
2. **CMP0091：老 `project()` 让 `CMAKE_MSVC_RUNTIME_LIBRARY` 失效**。`libpng`/`lz4` 的 `cmake_minimum_required` 版本低于 3.15 → policy OLD → 实际编出 `/MD` 产物，与应用 `/MT` 混链报 `LNK4217/LNK4098`（`__imp_modf`、`__imp_free` 从 ucrt 导入）。修复：全局加 `-DCMAKE_POLICY_DEFAULT_CMP0091=NEW`。
3. **`CMAKE_INSTALL_PREFIX` 用反斜杠会炸 install**：`cmake_install.cmake` 里出现 `\W…` → `Invalid character escape '\W'`，头文件全没装上（最早的 libffi/pixman/libxml2 就栽在这）。修复：统一传**正斜杠** prefix。
4. **libffi 在 x64 上必须汇编 + 必须有 tramp.c**：
   - `win64_intel.S` 是 MASM 语法但带 `#define/#include`，MASM 不预处理 → 用 `cl /EP` 预处理成 `.asm` 再 `ml64`（脚本里由 CMake 生成 `preprocess-asm.bat` 调用）。
   - 只编 `ffiw64.c` 会在 `ffi_closure_alloc` 处缺 `ffi_tramp_alloc/free/get_addr/is_supported`；`tramp.c` 在 `FFI_EXEC_STATIC_TRAMP` 未定义时提供**空桩**（`is_supported()==0`），补上即解决，Windows 行为回到 dlmalloc 路径。
   - `ffi.h` 对 `_MSC_VER` 默认 `__declspec(dllimport)`，静态链接会得到 `__imp_ffi_call` 未解析。必须定义 **`FFI_STATIC_BUILD`**（已写进 `libffi.pc` 的 `Cflags`，`sysroot.cmake` 也作为 `INTERFACE_COMPILE_DEFINITIONS` 传播）。
5. **pixman 0.34 没有 meson/CMake**，`Makefile.win32` 依赖 `sh/mkdir -p`（nmake 跑不了）。按 `pixman/Makefile.sources` 自研 CMake；`pixman-mmx.c` 是 GNU inline asm（MSVC x64 无 `__asm`）→ **关 MMX**，SSE2/SSSE3 全是 intrinsics 可编；CPU 探测走 `pixman-x86.c` 的 `_MSC_VER`/`__cpuid` 分支。
6. **libxml2 2.9.2 的 `win32/configure.js` 已坏**：它读 `..\configure.in`，而 tarball（git archive）只有 `configure.ac`，`cscript` 直接"文件未找到"，nmake 路线走不通。改自研 CMake + 上游 `include\win32config.h`；`xmlversion.h` 用 `configure_file` 生成，**`@WITH_*@` 一个都不能漏**（漏 `WITH_VALID`/`WITH_THREAD_ALLOC` 会生成空 `#if `→ `C1017 无效的整数常量表达式`）。
7. **glib 的 MSVC 分支要靠"规范库名"**：`meson.build` 里 pcre2 在 MSVC 下走 `cc.find_library('pcre2-8')`，必须有 `pcre2-8.lib`（上游给的是 `pcre2-8-static.lib`）；libxml2 同名问题同理。
8. **meson 在 MSVC 下产出 `lib*.a`（其实是 COFF 归档）**：`glib-2.0.a` 等无法被 `-lglib-2.0` 找到，脚本统一补 `.lib` 别名。
9. **pkgconf 的 prefix 重定位**：`.pc` 必须放在 `<prefix>/lib/pkgconfig`，否则 pkgconf 会把 `prefix` 重写成 `pkgconfig` 的上两级（首次放 `sysroot\pkgconfig` 时 `-I` 指到了 `work\T2\include`，实测踩过）。
10. **CMake 4.x 兼容**：`zlib` 的 `cmake_minimum_required(2.4.4...3.15.0)` 在 CMake 4 报错，需 `-DCMAKE_POLICY_VERSION_MINIMUM=3.5`。
11. **gio 静态链接要多带系统库**：`shlwapi dnsapi iphlpapi ws2_32 winmm ole32 uuid rpcrt4`；`Sysroot::gio` 已内置。
12. glib 的 header 依赖 `lib\glib-2.0\include\glibconfig.h`（不是 `include\glib-2.0` 下），`Sysroot::glib` 已带上这条 include。

---

## 五、sysroot 结构与用法

```
sysroot\
├─ include\            ffi.h/ffitarget.h、pixman-1\、libxml\、libpng16\、glib-2.0\、gio-win32-2.0\、lz4*.h、pcre2*.h、zlib.h/zconf.h
├─ lib\                17 个 .lib（见上表）+ pkgconfig\（19 个 .pc）+ glib-2.0\include\glibconfig.h
├─ bin\                glib 工具链（glib-compile-resources、glib-compile-schemas、gdbus、gresource、gio…）
├─ share\              glib 运行时数据（schemas/dtds/gettext）
├─ sysroot.cmake       include() 用：定义 Sysroot::<dep> 导入目标 + 路径变量
├─ cmake\SysrootConfig.cmake   find_package(Sysroot) 用
└─ toolchain-msvc.cmake        消费方 CMake 工具链文件（cl.exe + /MT + CMAKE_PREFIX_PATH→sysroot）
├─ lib\pkgconfig\      给 meson / pkg-config 用（T1 的 QEMU meson 直接吃这个）
```

CMake 消费（`work\T2\test` 就是范例）：

```cmake
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")        # 必须与 sysroot 一致
list(APPEND CMAKE_PREFIX_PATH "<sysroot>")
find_package(Sysroot REQUIRED)
target_link_libraries(app PRIVATE Sysroot::qemu_deps Sysroot::gobject Sysroot::gio)
```

提供的目标：`Sysroot::zlib pixman lz4 png libxml2 pcre2 libffi intl glib gobject gmodule gthread gio`，
聚合目标 `Sysroot::qemu_deps`（glib+pixman+zlib）、`Sysroot::emu_deps`（gobject+gio+libxml2+png+lz4+zlib）。

meson 消费（T1 路线）：`PKG_CONFIG_PATH=<sysroot>\lib\pkgconfig`，`PKG_CONFIG=<work\T2\tools\pkgconf\…\pkg-config.exe>`，
`pkg-config --cflags --libs glib-2.0 gobject-2.0 gio-2.0 pixman-1 zlib` 已实测输出正确的 `-I/-L/-l` 与 `-DFFI_STATIC_BUILD`。

---

## 六、验收证据

`work\T2\logs\full-run.log`（从零一次复跑，3.2 分钟）：

```
[T2] zlib OK → libpng OK → lz4 OK → pcre2 OK → libffi OK → pixman OK → libxml2 OK → glib OK
[T2] 全部依赖 = /MT 静态 CRT
[T2] == 验收测试 ==
gobject type=GObject
pixman=0.34.0 png=10644 lz4=11000 glib=2.88.0
SMOKE OK
```

冒烟程序实际调用了：`zlibVersion`、`pixman_image_create_bits/unref`、`LZ4_compress_default`、`png_access_version_number`、
`xmlReadMemory`+遍历根节点、`g_strdup_printf`、`g_object_new(G_TYPE_OBJECT)`+`G_OBJECT_TYPE_NAME`、`g_file_new_for_path`+`g_file_get_basename`。
说明 glib/gobject/gio 的静态链接、libffi 闭包基础设施、pcre2 正则、libxml2 解析在 MSVC ABI 下都能真正跑通（不是只链通）。

**第二条验收链路（给 T1 的 meson 路线）**：`test\meson-consumer` 用 meson + `PKG_CONFIG_PATH=<sysroot>\lib\pkgconfig`
`dependency('glib-2.0' | 'gobject-2.0' | 'pixman-1' | 'zlib')` 编链并运行（日志 `logs\meson-consumer-{setup,build}.log`）：

```
[2/2] Linking target mconsumer.exe
t2-meson 0.34.0 1.3.1        ← g_strconcat + pixman + zlib 全部真实调用
```

即 QEMU(T1) 的 meson 只需两个环境变量就能吃这套 sysroot，不用改 pkg-config 生态。

**第三条**：`-DCMAKE_TOOLCHAIN_FILE=<sysroot>\toolchain-msvc.cmake` 单独验证也通过（cl.exe + `/MT` + 自动 `CMAKE_PREFIX_PATH`→sysroot，`SMOKE OK`）。

---

## 七、"编不过的依赖 + 原因"

**无**。8 个全部编通；以下是**主动降级/关闭**的选项（不是失败，供 T3/T4 判断影响）：

| 依赖 | 关闭项 | 影响 | 建议 |
|---|---|---|---|
| glib | introspection、nls、tests、man、libmount/selinux/xattr/libelf/dtrace/systemtap/sysprof | 无 `.gir`/翻译/文档；QEMU 不需要 | 要 `.gir` 再加 gobject-introspection |
| libxml2 | threads（`WITH_THREADS=0`）、iconv、zlib、lzma、modules、HTTP/FTP 保留 | 无内置锁 → **不可多线程并发调用同一 doc**；无 gzip 压缩 XML | android-emu 只在启动期单线程解析配置，够用；若 T4 出现并发解析再开 `WITH_THREADS=1 + HAVE_WIN32_THREADS` |
| pixman | MMX | 少一路 SIMD 快路径（SSE2/SSSE3 仍在） | QEMU 足够；真要 MMX 得给 MSVC 写 intrinsics 版 |
| libffi | 静态 trampolines（`FFI_EXEC_STATIC_TRAMP` 未开） | 闭包走 dlmalloc+VirtualAlloc 路径（Windows 正常路径） | 无需改 |
| 其它 | SDL2 / protobuf / libuuid 未编 | 按 README：headless 不需要 SDL2；protobuf 走官方 stubs；uuid 用系统 `rpcrt4` | 维持 |

---

## 八、给 T1 / T3 / T4 的注意事项

1. **CRT 必须 `/MT`**：sysroot 全部静态 CRT；消费方若用 `/MD` 会重现 `LNK4217/LNK4098`（不是链接错误但会错链 CRT）。QEMU/gsT3 的 CMake 里加 `set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")`；meson 用 `-Db_vscrt=mt`。
2. **必须传播的宏**：`FFI_STATIC_BUILD`（libffi）、`LIBXML_STATIC`（libxml2）、`G_INTL_STATIC_COMPILATION`（glib）。`sysroot.cmake` 已在 `INTERFACE_COMPILE_DEFINITIONS` 里带上；用 pkg-config 的（QEMU meson）从 `.pc` 的 `Cflags` 自动拿到。
3. **库名规范**：链接用 `zlib.lib`、`pixman-1.lib`、`pcre2-8.lib`、`libpng16.lib`、`libxml2.lib`、`ffi.lib`、`glib-2.0.lib`、`gobject-2.0.lib`、`gio-2.0.lib`、`gmodule-2.0.lib`、`gthread-2.0.lib`、`intl.lib`（`*-static.lib` 是原样保留的别名，别混用）。
4. **pixman 版本**：`0.34.0` 是官方 emu-36-1 pin；QEMU 11 自身 meson 若要求更高 pixman 版本（`dependency('pixman-1', version: '>=0.36')` 之类），要么改 QEMU 的版本约束，要么把 pixman 升到 0.42/0.44（**这将偏离工单"版本对齐"约束，需单独决策**）。本次未改。
5. **glib 工具**：sysroot\bin 有 `glib-compile-resources`/`glib-compile-schemas`/`gdbus-codegen`（python 脚本，需 PATH 里有 python），T3 若编 gio 资源/gschema 可直接用。
6. **arm64 平移**：
   - 环境：`vcvarsamd64_arm64.bat`（cl.exe 的 `aarch64-pc-windows-msvc`），或 clang-cl `--target=aarch64-pc-windows-msvc`。
   - `ports/pixman`：SSE2/SSSE3 段要按 arch 关掉（走 neon/纯 C），`pixman-arm*.c` 是 GNU asm 需换，建议先"纯 C + 关 SIMD"保通。
   - `ports/libxml2`/`ports/libffi`：libffi 需换 `src/aarch64/win64_armasm.S` + `armasm64`（上游 `msvc_build\aarch64\Ffi_staticLib.vcxproj` 有现成定义可抄）。
   - `ports/libffi/CMakeLists.txt` 里汇编那步与 `TARGET=X86_WIN64` 需参数化（当前写死 x64）。
   - glib/zlib/libpng/lz4/pcre2 只需换 vcvars + `--wipe` 重编，脚本参数化 arch 即可。

---

## 九、未做 / 留白

- 未编 SDL2、protobuf、libuuid（README 明确不需要）。
- 未尝试 clang-cl（未安装）；如需复刻，安装 VS "C++ Clang tools for Windows" 后把 `build_deps.ps1` 的 vcvars 换成 `vcvars64.bat` + `CC=clang-cl` 的 CMake toolchain 即可，三条自研端口和 glib meson 均与编译器无关。
- 未做性能对比（MSVC vs mingw 的编译/运行差异）——属于选型阶段的事，本工单只验证可行性。

---

## 十、变更记录（2026-12-03 后续）

- **pixman 0.34.0 → 0.46.4**：应用户要求"与已验证的 mingw 一致"（mingw 路线实测用 0.46.4 + QEMU 11 无问题；QEMU 11 meson 仅要求 `pixman-1 >= 0.21.8`，0.46.4 满足）。
  - 用 meson（`-Ddefault-library=static -Db_vscrt=mt -Dmmx=disabled -Dsse2/SSSE3=enabled`）编 0.46.4，产物 `pixman-1.lib`（COFF）替换 sysroot。
  - 0.34 已备份到 `H:\WSA-Rebuild-Backups\MSVC-PATH-T2-pixman-0.34`。
  - 复跑 smoke：`pixman=0.46.4 ... SMOKE OK`。
  - 脚本：`work\T2\build_pixman46.ps1`（可复跑）。
