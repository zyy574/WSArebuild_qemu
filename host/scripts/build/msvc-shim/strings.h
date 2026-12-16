#pragma once
/* T1 local: strings.h for MSVC (strcasecmp -> _stricmp). */
#include <string.h>
#ifndef strcasecmp
#define strcasecmp _stricmp
#endif
#ifndef strncasecmp
#define strncasecmp _strnicmp
#endif