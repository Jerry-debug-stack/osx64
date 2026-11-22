#ifndef OS_NEWLIB_SYS_SYSMACROS_H
#define OS_NEWLIB_SYS_SYSMACROS_H

#include <sys/types.h>

#define major(dev) ((unsigned int)(((dev) >> 8) & 0xff))
#define minor(dev) ((unsigned int)((dev) & 0xff))
#define makedev(ma, mi) ((dev_t)((((ma) & 0xff) << 8) | ((mi) & 0xff)))

#endif
