/*
 * T1 Phase 2: forced-include prelude for clang-cl in MSVC driver mode.
 * Supplies the GCC-ish keywords QEMU 11 headers use that clang-cl only
 * exposes with double-underscore names, plus C++ std headers that the
 * ported aemu headers assume are visible transitively.
 * Declaration/preprocessor level only; no mingw code or libs.
 */
#pragma once

/* Windows headers define PAUSED as a macro, which collides with generated
 * QAPI enum members such as JOB_STATUS_PAUSED. */
#ifdef PAUSED
# undef PAUSED
#endif
#ifdef PAUSED_TOKEN
# undef PAUSED_TOKEN
#endif

/* Include the SDK socket ABI first: winsock2.h defines _WINSOCKAPI_, which
 * prevents a later winsock.h from being pulled in and colliding on
 * struct sockaddr / sockaddr_in. Also supplies struct timeval. */
#ifdef _MSC_VER
# include <winsock2.h>
#endif

#ifdef _MSC_VER
# ifndef __cplusplus
#  ifndef asm
#   define asm __asm__
#  endif
#  ifndef typeof
#   define typeof __typeof__
#  endif
#  ifndef __typeof
#   define __typeof __typeof__
#  endif
# endif
#endif

#ifdef __cplusplus
# include <cstddef>
# include <cstdint>
# include <optional>
# include <string_view>
# include <type_traits>
#endif

/* mingw-w64 provides these SEH wrapper macros; the MSVC SDK does not.
 * Map them to native MSVC SEH so oslib-win32.c compiles under clang-cl. */
#ifdef _MSC_VER
# ifndef __try1
#  define __try1(name) __try
# endif
# ifndef __except1
#  define __except1 __except(EXCEPTION_EXECUTE_HANDLER)
# endif
#endif
