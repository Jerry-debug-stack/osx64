#ifndef OS_NEWLIB_FNMATCH_H
#define OS_NEWLIB_FNMATCH_H

#include_next <fnmatch.h>

#ifndef FNM_LEADING_DIR
#define FNM_LEADING_DIR 0x08
#endif
#ifndef FNM_CASEFOLD
#define FNM_CASEFOLD 0x10
#endif

#endif
