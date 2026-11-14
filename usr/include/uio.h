#ifndef OS_USER_IO_H
#define OS_USER_IO_H

#include "sysapi.h"

/* Return count on success, bytes already written on a short write, or -1 if
 * no bytes could be written. A zero-byte write before completion is short. */
ssize_t u_write_all(int fd, const void *buffer, size_t count);

#endif
