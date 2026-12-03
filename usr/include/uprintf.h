#ifndef OS_USER_PRINTF
#define OS_USER_PRINTF

#include <stdint.h>

/* Returns the bytes stored, excluding NUL; zero capacity stores nothing. */
uint32_t u_format(char *buf, uint32_t capacity, const char *fmt, ...);
int printf(const char *fmt, ...);
int dprintf(int fd, const char *fmt, ...);
int sscanf(const char *str, const char *fmt, ...);

#endif
