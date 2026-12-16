/*
 * T1 local probe shim (NOT for release): minimal POSIX surface for QEMU osdep.h
 * under MSVC ABI. No mingw headers/libs are used.
 */
#pragma once
#include <io.h>
#include <process.h>
#include <basetsd.h>
#ifndef _SSIZE_T_DEFINED
#define _SSIZE_T_DEFINED
typedef SSIZE_T ssize_t;
#endif
#ifndef _T1_POSIX_TYPES_DEFINED
#define _T1_POSIX_TYPES_DEFINED
typedef int mode_t;
#ifndef _AEMU_SYS_TYPES_H_  /* aemu36/windows/includes/sys/types.h already has pid_t */
typedef unsigned int pid_t;
#endif
typedef unsigned int uid_t;
typedef unsigned int gid_t;
#endif
#define read   _read
#define write  _write
#define close  _close
#define access _access
#define unlink _unlink
#define getpid _getpid
#ifndef R_OK
#define R_OK 4
#endif
#ifndef W_OK
#define W_OK 2
#endif
#ifndef X_OK
#define X_OK 1
#endif
#ifndef F_OK
#define F_OK 0
#endif
#ifndef STDIN_FILENO
#define STDIN_FILENO 0
#endif
#ifndef STDOUT_FILENO
#define STDOUT_FILENO 1
#endif
#ifndef STDERR_FILENO
#define STDERR_FILENO 2
#endif
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#ifndef _T1_MKSTEMP_DEFINED
#define _T1_MKSTEMP_DEFINED
static inline int mkstemp(char *tmpl) {
    if (_mktemp_s(tmpl, strlen(tmpl) + 1) != 0) {
        return -1;
    }
    return _open(tmpl, _O_CREAT | _O_EXCL | _O_RDWR, _S_IREAD | _S_IWRITE);
}
#endif
#ifndef O_ACCMODE
#define O_ACCMODE _O_ACCMODE
#endif
#ifndef _O_ACCMODE
#define _O_ACCMODE 0x0003
#endif
#define off64_t int64_t
#include <direct.h>
#include <stdint.h>
#ifndef SSIZE_MAX
#define SSIZE_MAX INTPTR_MAX
#endif
#ifndef _S_ISDIR
#define _S_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#endif
#ifndef _S_ISREG
#define _S_ISREG(m) (((m) & _S_IFMT) == _S_IFREG)
#endif
#ifndef S_ISDIR
#define S_ISDIR _S_ISDIR
#endif
#ifndef S_ISREG
#define S_ISREG _S_ISREG
#endif
#ifndef S_IRUSR
#define S_IRUSR _S_IREAD
#endif
#ifndef S_IWUSR
#define S_IWUSR _S_IWRITE
#endif
#ifndef S_IXUSR
#define S_IXUSR _S_IEXEC
#endif
#ifndef _S_IFIFO
#define _S_IFIFO 0x1000
#endif
#ifndef _S_ISFIFO
#define _S_ISFIFO(m) (((m) & _S_IFMT) == _S_IFIFO)
#endif
#ifndef S_ISFIFO
#define S_ISFIFO _S_ISFIFO
#endif
#define sleep _sleep
#define usleep(us) Sleep((DWORD)((us) / 1000))
#define rmdir _rmdir
#include <time.h>
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 1
#endif
static inline int clock_gettime(int clk_id, struct timespec *ts) {
    (void)clk_id;
    return timespec_get(ts, TIME_UTC);
}
