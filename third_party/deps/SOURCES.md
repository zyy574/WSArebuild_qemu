# deps-src — 依赖源码清单（MSVC 路线统一预下载）

> 本目录为 MSVC(clang-cl) 路线各工单（T1–T4）**统一预下载**的第三方依赖源码。
> 工单执行时：把需要的 tar 包**拷贝到自己的 `work\<工单>\` 目录再解压/编译**，不要原地改这里。
> 版本策略：**能用官方 emu-36-1 pin 就用官方 pin**；官方无显式 pin 的用 A03（mingw 路线已验证）版本。

## 已下载（8 个，均为真实源码包）

| 文件 | 版本 | 用途 | 用于工单 | 版本来源 |
|---|---|---|---|---|
| `glib-2.88.0.tar.xz` | 2.88.0 | QEMU 依赖（GObject/GIO） | T1,T2 | A03 已验证（官方无显式 pin） |
| `pixman-0.46.4.tar.gz` | 0.46.4 | QEMU 依赖（像素） | T1,T2 | **改为与已验证 mingw 一致**（原 0.34.0 官方 pin 已备份到 `H:\WSA-Rebuild-Backups\MSVC-PATH-T2-pixman-0.34`；0.46.4 源码在 `work\T2\src\pixman-0.46.4.tar.gz`，用 meson 编） |
| `libffi-3.5.2.tar.gz` | 3.5.2 | glib 依赖（FFI） | T2 | A03 已验证 |
| `pcre2-10.46.tar.gz` | 10.46 | glib 依赖（正则） | T2 | A03 已验证 |
| `zlib-1.3.1.tar.gz` | 1.3.1 | QEMU/gfxstream 压缩 | T1,T2,T3 | 稳定版 |
| `libpng-1.6.44.tar.gz` | 1.6.44 | gfxstream 图像 | T2,T3 | 稳定版 |
| `lz4-1.10.0.tar.gz` | 1.10.0 | gfxstream/android-emu 压缩 | T2,T3 | 稳定版 |
| `libxml2-2.9.2.tar.gz` | 2.9.2 | gfxstream/android-emu 配置解析 | T2,T3,T4 | **官方 emu-36-1 pin**（emu-libxml2-config.cmake） |

下载来源：glib→download.gnome.org；pixman→cairographics.org；libffi/pcre2/zlib/libpng/lz4→github releases；libxml2→github GNOME/libxml2 tag v2.9.2。

## 明确**不需要**下载的

| 依赖 | 原因 |
|---|---|
| **libuuid / util-linux** | 官方 `emu-uuid-config.cmake`：Windows 用系统 `rpcrt4`（UuidCreate），无需第三方库 |
| **protobuf** | T4 用官方 `stubs/gfxstream-stubs.cpp` 桩掉 crashpad/protobuf 长尾；如确需再单独下 |
| **SDL2** | headless 运行不需要 UI；如做有界面再下 |
| **swiftshader / ANGLE / vulkan** | 运行时渲染库；运行 bin 已有 libEGL/libGLESv2/libgallium_wgl/opengl32，构建期 `AEMU_LIBS_ONLY` 不需要 |

## 已在本地、无需下载的源码/资源（工单直接引用，只读拷贝）

| 资源 | 路径 |
|---|---|
| QEMU 11 源（mingw 构建树） | WSL `/home/zyy/ex5/qemu-src-x64`；或 `F:\WorkBuddy\WSArebuild\qemu-src` |
| gfxstream gs36 | `D:\gs36` |
| aemu36 | `D:\aemu36` |
| abseil36 | `D:\abseil36` |
| emufork（emu-36-1） | `F:\WorkBuddy\WSArebuild\output\emufork` |
| flatbuffers 头 | WSL `/mnt/d/flatbuffers/include` |
| host-common 头（opengles.h 等） | `D:\gs36\host\gl\gl-host-common\include\host-common\opengles.h`、`D:\aemu36\host-common\include\host-common\vm_operations.h` |
| clang-cl + Windows SDK | 已装 VS 2022/18 + Win SDK 26100 |
| cmake / ninja / python | 已装 |

## 校验

```bash
# 在 WSL 里可这样复核（应全部为 gzip/xz 压缩数据，非 HTML）
file *.tar.gz *.tar.xz
```