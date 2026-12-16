/* T1: forced-include compat for libslirp built under clang-cl/MSVC ABI.
 * libslirp assumes a POSIX libc (mingw); MSVC needs the underscore forms. */
#pragma once

#ifndef _WINSOCKAPI_
# include <winsock2.h>
#endif
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>

#ifndef _SSIZE_T_DEFINED
# define _SSIZE_T_DEFINED
typedef SSIZE_T ssize_t;
#endif

#ifndef open
# define open  _open
#endif
#ifndef close
# define close _close
#endif
#ifndef read
# define read  _read
#endif
#ifndef write
# define write _write
#endif
#ifndef lseek
# define lseek _lseek
#endif
#ifndef fsync
# define fsync _commit
#endif
#ifndef ftruncate
# define ftruncate(fd, len) _chsize_s((fd), (long long)(len))
#endif
#ifndef strcasecmp
# define strcasecmp _stricmp
#endif
#ifndef strncasecmp
# define strncasecmp _strnicmp
#endif
#ifndef strdup
# define strdup _strdup
#endif

#ifndef O_ACCMODE
# define O_ACCMODE _O_ACCMODE
#endif

#ifndef S_IRUSR
# define S_IRUSR _S_IREAD
#endif
#ifndef S_IWUSR
# define S_IWUSR _S_IWRITE
#endif
