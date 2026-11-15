#ifndef OS_STRING_H
#define OS_STRING_H

#include <stdint.h>
#include <stddef.h>

void *memcpy(void *dest, const void *source, size_t length);
void *memmove(void *dest, const void *src, size_t n);
int memcmp(const void *a, const void *b, size_t length);
uint32_t strlen(const char* str);
uint32_t strcpy(char* dest, char* source);
uint8_t strcmp(const char *s1, const char *s2);
char *kstrdup(const char *s);
char *strchr(const char *s, int c);
char *strrchr(const char *s, int c);
char *strtok_r(char *str, const char *delim, char **saveptr);
int strncmp(const char *s1, const char *s2, uint64_t n);
void *memset(void *dest, int data, size_t size);

#endif
