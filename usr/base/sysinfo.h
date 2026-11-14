#ifndef OS_BASE_SYSINFO_H
#define OS_BASE_SYSINFO_H
#include <stddef.h>

/* Return 1 for a directory entry, 0 for end, -1 for malformed data. */
int sysinfo_next_dir(int fd, char *name, size_t capacity);
/* Read one short newline-terminated /sys attribute into a C string. */
int sysinfo_read_attr(const char *dir, const char *attr,
                      char *value, size_t capacity);

#endif
