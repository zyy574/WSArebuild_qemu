# T2 sysroot 验收工程：find_package(Sysroot) + 静态链接 + 运行冒烟
cmake_minimum_required(VERSION 3.20)
project(sysroot_smoke C)

# 与 sysroot 一致：静态 CRT
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

if(NOT DEFINED T2_SYSROOT)
  message(FATAL_ERROR "请用 -DT2_SYSROOT=<sysroot 目录> 指定 T2 sysroot")
endif()

list(APPEND CMAKE_PREFIX_PATH "${T2_SYSROOT}")
find_package(Sysroot REQUIRED)

add_executable(smoke smoke.c)
target_compile_options(smoke PRIVATE /utf-8)
target_link_libraries(smoke PRIVATE
  Sysroot::qemu_deps        # glib + pixman + zlib
  Sysroot::gobject          # + libffi
  Sysroot::gio              # + gmodule + zlib
  Sysroot::libxml2
  Sysroot::png
  Sysroot::lz4
)

