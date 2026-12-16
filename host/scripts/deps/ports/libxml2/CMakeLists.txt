# libxml2 2.9.2 MSVC 静态库构建 — T2 自研 CMake 移植
# 2.9.2 的 win32/configure.js 依赖已不存在的 configure.in，故不用 nmake 路线，
# 直接按 Makefile.am 的 libxml2_la_SOURCES 源集合编，配置用 include/win32config.h。
# 用法: cmake -S ports/libxml2 -B build/libxml2 -DSRC_DIR=<libxml2 源码目录>
cmake_minimum_required(VERSION 3.20)
project(libxml2 C)

if(NOT DEFINED SRC_DIR)
  message(FATAL_ERROR "SRC_DIR not set")
endif()

# ---- config.h / xmlversion.h ---------------------------------------------------
set(GEN_INC ${CMAKE_CURRENT_BINARY_DIR}/include)
file(MAKE_DIRECTORY ${GEN_INC}/libxml)
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/config.h [=[
/* hand-written config.h for MSVC x64 static build (delegates to libxml2's win32config.h) */
#include <win32config.h>
]=])

set(VERSION "2.9.2")
set(LIBXML_VERSION_NUMBER "20902")
set(LIBXML_VERSION_EXTRA "")
set(MODULE_EXTENSION ".dll")
set(WITH_TREE 1)
set(WITH_VALID 1)
set(WITH_OUTPUT 1)
set(WITH_PUSH 1)
set(WITH_READER 1)
set(WITH_PATTERN 1)
set(WITH_WRITER 1)
set(WITH_SAX1 1)
set(WITH_HTTP 1)
set(WITH_FTP 1)
set(WITH_HTML 1)
set(WITH_XPATH 1)
set(WITH_XPTR 1)
set(WITH_XINCLUDE 1)
set(WITH_C14N 1)
set(WITH_CATALOG 1)
set(WITH_DOCB 1)
set(WITH_LEGACY 1)
set(WITH_SCHEMAS 1)
set(WITH_SCHEMATRON 1)
set(WITH_REGEXPS 1)
set(WITH_MODULES 0)
set(WITH_ISO8859X 1)
set(WITH_DEBUG 0)
set(WITH_MEM_DEBUG 0)
set(WITH_RUN_DEBUG 0)
set(WITH_TRIO 0)
set(WITH_THREADS 0)
set(WITH_THREAD_ALLOC 0)
set(WITH_ICONV 0)
set(WITH_ICU 0)
set(WITH_LZMA 0)
set(WITH_ZLIB 0)
configure_file(${SRC_DIR}/include/libxml/xmlversion.h.in ${GEN_INC}/libxml/xmlversion.h @ONLY)

# ---- 源集合（对齐 Makefile.am: libxml2_la_SOURCES） -----------------------------
set(LIBXML2_SOURCES
  ${SRC_DIR}/SAX.c
  ${SRC_DIR}/entities.c
  ${SRC_DIR}/encoding.c
  ${SRC_DIR}/error.c
  ${SRC_DIR}/parserInternals.c
  ${SRC_DIR}/parser.c
  ${SRC_DIR}/tree.c
  ${SRC_DIR}/hash.c
  ${SRC_DIR}/list.c
  ${SRC_DIR}/xmlIO.c
  ${SRC_DIR}/xmlmemory.c
  ${SRC_DIR}/uri.c
  ${SRC_DIR}/valid.c
  ${SRC_DIR}/xlink.c
  ${SRC_DIR}/HTMLparser.c
  ${SRC_DIR}/HTMLtree.c
  ${SRC_DIR}/debugXML.c
  ${SRC_DIR}/xpath.c
  ${SRC_DIR}/xpointer.c
  ${SRC_DIR}/xinclude.c
  ${SRC_DIR}/nanohttp.c
  ${SRC_DIR}/nanoftp.c
  ${SRC_DIR}/DOCBparser.c
  ${SRC_DIR}/catalog.c
  ${SRC_DIR}/globals.c
  ${SRC_DIR}/threads.c
  ${SRC_DIR}/c14n.c
  ${SRC_DIR}/xmlstring.c
  ${SRC_DIR}/buf.c
  ${SRC_DIR}/xmlregexp.c
  ${SRC_DIR}/xmlschemas.c
  ${SRC_DIR}/xmlschemastypes.c
  ${SRC_DIR}/xmlunicode.c
  ${SRC_DIR}/xmlreader.c
  ${SRC_DIR}/relaxng.c
  ${SRC_DIR}/dict.c
  ${SRC_DIR}/SAX2.c
  ${SRC_DIR}/xmlwriter.c
  ${SRC_DIR}/legacy.c
  ${SRC_DIR}/chvalid.c
  ${SRC_DIR}/pattern.c
  ${SRC_DIR}/xmlsave.c
  ${SRC_DIR}/xmlmodule.c
  ${SRC_DIR}/schematron.c
)

add_library(libxml2 STATIC ${LIBXML2_SOURCES})
set_target_properties(libxml2 PROPERTIES OUTPUT_NAME libxml2)

target_include_directories(libxml2 PUBLIC
  ${GEN_INC}
  ${SRC_DIR}/include
  ${SRC_DIR}
)
target_include_directories(libxml2 PRIVATE ${CMAKE_CURRENT_BINARY_DIR})

target_compile_definitions(libxml2 PUBLIC LIBXML_STATIC)
target_compile_definitions(libxml2 PRIVATE
  HAVE_CONFIG_H
  _CRT_SECURE_NO_WARNINGS
  _CRT_NONSTDC_NO_DEPRECATE
  WIN32
  _WINDOWS
  _MBCS
)

if(MSVC)
  target_compile_options(libxml2 PRIVATE /W1 /wd4244 /wd4267 /wd4996 /wd4018 /wd4133)
endif()

install(TARGETS libxml2 ARCHIVE DESTINATION lib)
install(DIRECTORY ${SRC_DIR}/include/libxml DESTINATION include
        FILES_MATCHING PATTERN "*.h")
install(FILES ${GEN_INC}/libxml/xmlversion.h DESTINATION include/libxml)
