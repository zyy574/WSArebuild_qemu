# libffi x64 (X86_WIN64) MSVC 静态库构建 — T2 自研 CMake 移植
# 用法: cmake -S ports/libffi -B build/libffi -DSRC_DIR=<libffi 源码目录>
cmake_minimum_required(VERSION 3.20)
project(libffi C ASM_MASM)

if(NOT DEFINED SRC_DIR)
  message(FATAL_ERROR "SRC_DIR not set")
endif()

# ---- 生成 ffi.h / fficonfig.h -------------------------------------------------
set(GEN_INC ${CMAKE_CURRENT_BINARY_DIR}/include)
file(MAKE_DIRECTORY ${GEN_INC})
set(TARGET "X86_WIN64")
set(HAVE_LONG_DOUBLE "0")          # MSVC x64 上 long double == double(8字节)
set(FFI_EXEC_TRAMPOLINE_TABLE "0")
set(VERSION "3.5.2")
set(FFI_VERSION_STRING "3.5.2")
set(FFI_VERSION_NUMBER "30502")
configure_file(${SRC_DIR}/include/ffi.h.in ${GEN_INC}/ffi.h @ONLY)

file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/fficonfig.h [=[
/* hand-written fficonfig.h (replaces autoconf output) for MSVC x64 / X86_WIN64 */
#define PACKAGE "libffi"
#define PACKAGE_NAME "libffi"
#define PACKAGE_VERSION "3.5.2"
#define PACKAGE_STRING "libffi 3.5.2"
#define PACKAGE_TARNAME "libffi"
#define PACKAGE_BUGREPORT "https://github.com/libffi/libffi/issues"
#define PACKAGE_URL ""
#define VERSION "3.5.2"
#define SIZEOF_DOUBLE 8
#define SIZEOF_LONG_DOUBLE 8
#define SIZEOF_SIZE_T 8
#define HAVE_STDINT_H 1
#define HAVE_STDIO_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRING_H 1
#define HAVE_MEMCPY 1
#define STDC_HEADERS 1
#define LT_OBJDIR ".libs/"

#ifdef LIBFFI_ASM
#define FFI_HIDDEN(name)
#else
#define FFI_HIDDEN
#endif
]=])

# ---- win64 汇编：cl /EP 预处理 .S 后再用 ml64 汇编 ------------------------------
set(PP_ASM ${CMAKE_CURRENT_BINARY_DIR}/win64_intel.asm)
set(PP_BAT ${CMAKE_CURRENT_BINARY_DIR}/preprocess-asm.bat)
file(WRITE ${PP_BAT} "@echo off\r\ncl /nologo /EP /D X86_WIN64 \"-I${CMAKE_CURRENT_BINARY_DIR}\" \"-I${GEN_INC}\" \"-I${SRC_DIR}/include\" \"-I${SRC_DIR}/src\" \"-I${SRC_DIR}/src/x86\" \"${SRC_DIR}/src/x86/win64_intel.S\" > \"${PP_ASM}\"\r\n")
add_custom_command(
  OUTPUT ${PP_ASM}
  COMMAND cmd /c ${PP_BAT}
  DEPENDS ${SRC_DIR}/src/x86/win64_intel.S
  COMMENT "Preprocessing win64_intel.S with cl /EP"
  VERBATIM
)
set_source_files_properties(${PP_ASM} PROPERTIES LANGUAGE ASM_MASM)

# ---- 静态库 -------------------------------------------------------------------
add_library(ffi STATIC
  ${SRC_DIR}/src/closures.c
  ${SRC_DIR}/src/dlmalloc.c
  ${SRC_DIR}/src/prep_cif.c
  ${SRC_DIR}/src/types.c
  ${SRC_DIR}/src/raw_api.c
  ${SRC_DIR}/src/java_raw_api.c
  ${SRC_DIR}/src/tramp.c
  ${SRC_DIR}/src/x86/ffi.c
  ${SRC_DIR}/src/x86/ffiw64.c
  ${PP_ASM}
)

target_include_directories(ffi PUBLIC
  ${GEN_INC}
  ${SRC_DIR}/include
  ${SRC_DIR}/src
  ${SRC_DIR}/src/x86
  ${CMAKE_CURRENT_BINARY_DIR}
)

target_compile_definitions(ffi PUBLIC X86_WIN64 FFI_STATIC_BUILD)
target_compile_definitions(ffi PRIVATE USE_DL_PREFIX)

set_target_properties(ffi PROPERTIES OUTPUT_NAME ffi)

if(MSVC)
  target_compile_options(ffi PRIVATE $<$<COMPILE_LANGUAGE:C>:/W3 /wd4244 /wd4267 /wd4996>)
endif()

# ---- 安装到 sysroot ------------------------------------------------------------
install(TARGETS ffi ARCHIVE DESTINATION lib)
install(FILES ${GEN_INC}/ffi.h ${SRC_DIR}/src/x86/ffitarget.h
              ${SRC_DIR}/include/ffi_common.h ${SRC_DIR}/include/ffi_cfi.h
        DESTINATION include)

