#ifndef STRING_H
#define STRING_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

void *memcpy(void *dest, const void *source, size_t length);
void *memmove(void *dest, const void *src, size_t n);
int memcmp(const void *a, const void *b, size_t length);
size_t strlen(const char *str);
char *strcpy(char *dest, const char *source);
/* Copy with NUL termination; return false when capacity is insufficient. */
bool u_copy_string(char *dest, size_t capacity, const char *source);
int strcmp(const char *s1, const char *s2);
char *strchr(const char *s, int c);
char *strstr(const char *haystack, const char *needle);
char *strrchr(const char *s, int c);
char *strtok_r(char *str, const char *delim, char **saveptr);
int strncmp(const char *s1, const char *s2, size_t n);
void *memset(void *dest, int data, size_t size);

#endif
