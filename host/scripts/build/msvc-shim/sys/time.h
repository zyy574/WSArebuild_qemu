/* T1 local probe shim: sys/time.h surface for MSVC ABI.
 * Use the Windows SDK's struct timeval (from winsock2.h) instead of defining
 * our own, otherwise os-win32.h -> winsock2.h redefines it. */
#pragma once
#include <winsock2.h>
int gettimeofday(struct timeval *tv, void *tz);
