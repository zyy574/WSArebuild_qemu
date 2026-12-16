# libffi aarch64 (AARCH64, Windows ARM64) MSVC static port -- T2 arm64 sysroot.
# Mirror of ports/libffi (x86_64), differences:
#   sources: src/aarch64/ffi.c instead of src/x86/ffi.c + ffiw64.c
#   asm:     src/aarch64/win64_armasm.S preprocessed with cl /EP, assembled by
#            armasm64 (CMake ASM_MASM + MSVC/ARM64 picks armasm64 automatically;
#            needs ksarm64.h from the SDK, on INCLUDE via vcvarsx86_arm64)
# Usage: cmake -S ports-arm64/libffi -B build/libffi -DSRC_DIR=<libffi source dir>
cmake_minimum_required(VERSION 3.20)
# NOTE: no ASM_MASM language. CMake's ASM_MASM rules assume ml64-style flags
# (-c/-Fo/-D...) that armasm64 rejects; we assemble via custom command instead.
project(libffi C)

if(NOT DEFINED SRC_DIR)
  message(FATAL_ERROR "SRC_DIR not set")
endif()

# ---- generate ffi.h / fficonfig.h -------------------------------------------
set(GEN_INC ${CMAKE_CURRENT_BINARY_DIR}/include)
file(MAKE_DIRECTORY ${GEN_INC})
set(TARGET "AARCH64")
set(HAVE_LONG_DOUBLE "0")          # MSVC arm64: long double == double (8 bytes)
set(FFI_EXEC_TRAMPOLINE_TABLE "0")
set(VERSION "3.5.2")
set(FFI_VERSION_STRING "3.5.2")
set(FFI_VERSION_NUMBER "30502")
configure_file(${SRC_DIR}/include/ffi.h.in ${GEN_INC}/ffi.h @ONLY)

file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/fficonfig.h [=[
/* hand-written fficonfig.h (replaces autoconf output) for MSVC aarch64 / AARCH64 */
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

# ---- win64 arm64 asm: cl /EP preproc win64_armasm.S -> armasm64 input --------
set(PP_ASM ${CMAKE_CURRENT_BINARY_DIR}/win64_armasm.asm)
set(PP_BAT ${CMAKE_CURRENT_BINARY_DIR}/preprocess-asm.bat)
file(WRITE ${PP_BAT} "@echo off\r\ncl /nologo /EP /D AARCH64 \"-I${CMAKE_CURRENT_BINARY_DIR}\" \"-I${GEN_INC}\" \"-I${SRC_DIR}/include\" \"-I${SRC_DIR}/src\" \"-I${SRC_DIR}/src/aarch64\" \"${SRC_DIR}/src/aarch64/win64_armasm.S\" > \"${PP_ASM}\"\r\n")
add_custom_command(
  OUTPUT ${PP_ASM}
  COMMAND cmd /c ${PP_BAT}
  DEPENDS ${SRC_DIR}/src/aarch64/win64_armasm.S
  COMMENT "Preprocessing win64_armasm.S with cl /EP"
  VERBATIM
)
# Assemble with armasm64 directly (CMake ASM_MASM rules are ml64-flavoured).
find_program(ARMASM64_EXE armasm64
  HINTS "C:/Program Files/Microsoft Visual Studio/18/Community/VC/Tools/MSVC/14.51.36231/bin/Hostx64/arm64")
if(NOT ARMASM64_EXE)
  message(FATAL_ERROR "armasm64.exe not found (set ARMASM64_EXE)")
endif()
set(PP_OBJ ${CMAKE_CURRENT_BINARY_DIR}/win64_armasm.obj)
add_custom_command(
  OUTPUT ${PP_OBJ}
  COMMAND ${ARMASM64_EXE} -o ${PP_OBJ} ${PP_ASM}
  DEPENDS ${PP_ASM}
  COMMENT "Assembling win64_armasm.asm with armasm64"
  VERBATIM
)
set_source_files_properties(${PP_OBJ} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)

# ---- static library ----------------------------------------------------------
add_library(ffi STATIC
  ${SRC_DIR}/src/closures.c
  ${SRC_DIR}/src/dlmalloc.c
  ${SRC_DIR}/src/prep_cif.c
  ${SRC_DIR}/src/types.c
  ${SRC_DIR}/src/raw_api.c
  ${SRC_DIR}/src/java_raw_api.c
  ${SRC_DIR}/src/tramp.c
  ${SRC_DIR}/src/aarch64/ffi.c
  ${PP_OBJ}
)

target_include_directories(ffi PUBLIC
  ${GEN_INC}
  ${SRC_DIR}/include
  ${SRC_DIR}/src
  ${SRC_DIR}/src/aarch64
  ${CMAKE_CURRENT_BINARY_DIR}
)

# C-only: armasm64 rejects -D<name> define flags that ml64 accepts.
target_compile_definitions(ffi PUBLIC $<$<COMPILE_LANGUAGE:C>:AARCH64> $<$<COMPILE_LANGUAGE:C>:FFI_STATIC_BUILD>)
target_compile_definitions(ffi PRIVATE $<$<COMPILE_LANGUAGE:C>:USE_DL_PREFIX>)

set_target_properties(ffi PROPERTIES OUTPUT_NAME ffi)

if(MSVC)
  target_compile_options(ffi PRIVATE $<$<COMPILE_LANGUAGE:C>:/W3 /wd4244 /wd4267 /wd4996>)
endif()

# ---- install into sysroot ----------------------------------------------------
install(TARGETS ffi ARCHIVE DESTINATION lib)
install(FILES ${GEN_INC}/ffi.h ${SRC_DIR}/src/aarch64/ffitarget.h
              ${SRC_DIR}/include/ffi_common.h ${SRC_DIR}/include/ffi_cfi.h
        DESTINATION include)
