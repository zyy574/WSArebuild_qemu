#pragma once
/* T1 local: minimal sys/cdefs.h for aemu36 headers under MSVC. */
#ifndef _SYS_CDEFS_H
#define _SYS_CDEFS_H
#define __BEGIN_DECLS
#define __END_DECLS
#define __THROW
#define __THROWNL
#define __P(args) args
#define __PMT(args) args
#define __CONCAT(x,y) x##y
#define __STRING(x) #x
#define __ptr_t void *
#define __BEGIN_NAMESPACE_STD
#define __END_NAMESPACE_STD
#define __USING_NAMESPACE_STD
#endif