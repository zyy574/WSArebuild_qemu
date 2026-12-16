# pixman 0.34.0 MSVC 静态库构建 — T2 自研 CMake 移植
# pixman 0.34 只有 autotools + GNU-make 风格的 Makefile.win32（依赖 sh 工具），
# 这里按 pixman/Makefile.sources 的源集合直接用 CMake 编，SSE2/SSSE3 走 MSVC intrinsics。
# 用法: cmake -S ports/pixman -B build/pixman -DSRC_DIR=<pixman 源码目录>
cmake_minimum_required(VERSION 3.20)
project(pixman C)

if(NOT DEFINED SRC_DIR)
  message(FATAL_ERROR "SRC_DIR not set")
endif()

set(PIXMAN_DIR ${SRC_DIR}/pixman)

set(PIXMAN_SOURCES
  ${PIXMAN_DIR}/pixman.c
  ${PIXMAN_DIR}/pixman-access.c
  ${PIXMAN_DIR}/pixman-access-accessors.c
  ${PIXMAN_DIR}/pixman-bits-image.c
  ${PIXMAN_DIR}/pixman-combine32.c
  ${PIXMAN_DIR}/pixman-combine-float.c
  ${PIXMAN_DIR}/pixman-conical-gradient.c
  ${PIXMAN_DIR}/pixman-filter.c
  ${PIXMAN_DIR}/pixman-x86.c
  ${PIXMAN_DIR}/pixman-mips.c
  ${PIXMAN_DIR}/pixman-arm.c
  ${PIXMAN_DIR}/pixman-ppc.c
  ${PIXMAN_DIR}/pixman-edge.c
  ${PIXMAN_DIR}/pixman-edge-accessors.c
  ${PIXMAN_DIR}/pixman-fast-path.c
  ${PIXMAN_DIR}/pixman-glyph.c
  ${PIXMAN_DIR}/pixman-general.c
  ${PIXMAN_DIR}/pixman-gradient-walker.c
  ${PIXMAN_DIR}/pixman-image.c
  ${PIXMAN_DIR}/pixman-implementation.c
  ${PIXMAN_DIR}/pixman-linear-gradient.c
  ${PIXMAN_DIR}/pixman-matrix.c
  ${PIXMAN_DIR}/pixman-noop.c
  ${PIXMAN_DIR}/pixman-radial-gradient.c
  ${PIXMAN_DIR}/pixman-region16.c
  ${PIXMAN_DIR}/pixman-region32.c
  ${PIXMAN_DIR}/pixman-solid-fill.c
  ${PIXMAN_DIR}/pixman-timer.c
  ${PIXMAN_DIR}/pixman-trap.c
  ${PIXMAN_DIR}/pixman-utils.c
  # SSE2 / SSSE3（intrinsics 实现，MSVC 可用；MMX 是 GNU asm，MSVC x64 不支持故关闭）
  ${PIXMAN_DIR}/pixman-sse2.c
  ${PIXMAN_DIR}/pixman-ssse3.c
)

add_library(pixman STATIC ${PIXMAN_SOURCES})
set_target_properties(pixman PROPERTIES OUTPUT_NAME pixman-1)

target_include_directories(pixman PUBLIC ${SRC_DIR} ${PIXMAN_DIR})

target_compile_definitions(pixman PUBLIC
  "PACKAGE=pixman-1"
  "PACKAGE_VERSION=\"0.34.0\""
  "PACKAGE_BUGREPORT=\"\""
  USE_SSE2
  USE_SSSE3
  _CRT_SECURE_NO_WARNINGS
  _CRT_NONSTDC_NO_DEPRECATE
)

if(MSVC)
  target_compile_options(pixman PRIVATE /W2 /wd4244 /wd4267 /wd4996 /wd4018 /wd4146)
  # SSE2 在 x64 上是默认开启的；x86 32 位构建需要 /arch:SSE2
  if(CMAKE_SIZEOF_VOID_P EQUAL 4)
    target_compile_options(pixman PRIVATE /arch:SSE2)
  endif()
endif()

install(TARGETS pixman ARCHIVE DESTINATION lib)
install(FILES ${PIXMAN_DIR}/pixman.h ${PIXMAN_DIR}/pixman-version.h
        DESTINATION include/pixman-1)
