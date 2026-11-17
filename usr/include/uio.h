#ifndef OS_USER_IO_H
#define OS_USER_IO_H

#include "sysapi.h"

/* Return count on success, bytes already written on a short write, or the
 * underlying OS_ERR_* when no bytes were written. A zero-byte write before
 * completion returns OS_ERR_IO. */
ssize_t u_write_all(int fd, const void *buffer, size_t count);

#endif
