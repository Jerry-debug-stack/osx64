#include <stdint.h>
#include "ustring.h"

void *memcpy(void *dest, const void *source, size_t length)
{
    uint8_t *d = dest;
    const uint8_t *s = source;
    for (size_t i = 0; i < length; i++)
        d[i] = s[i];
    return dest;
}

void *memmove(void *dest, const void *src, size_t n)
{
    unsigned char *d = dest;
    const unsigned char *s = src;
    if (d < s) {
        for (size_t i = 0; i < n; i++)
            d[i] = s[i];
    } else if (d > s) {
        for (size_t i = n; i > 0; i--)
            d[i - 1] = s[i - 1];
    }
    return dest;
}

int memcmp(const void *a, const void *b, size_t length)
{
    const uint8_t *p = a;
    const uint8_t *q = b;
    for (size_t i = 0; i < length; i++)
        if (p[i] != q[i])
            return (int)p[i] - (int)q[i];
    return 0;
}

size_t strlen(const char *str)
{
    size_t length = 0;
    while (str[length])
        length++;
    return length;
}

char *strcpy(char *dest, const char *source)
{
    size_t i = 0;
    while (source[i]) {
        dest[i] = source[i];
        i++;
    }
    dest[i] = 0;
    return dest;
}

bool u_copy_string(char *dest, size_t capacity, const char *source)
{
    if (!dest || !source || !capacity)
        return false;
    size_t i = 0;
    while (i < capacity - 1 && source[i]) {
        dest[i] = source[i];
        i++;
    }
    dest[i] = '\0';
    return source[i] == '\0';
}

int strcmp(const char *s1, const char *s2)
{
    while (*s1 && (*s1 == *s2)) {
        s1++;
        s2++;
    }
    return (int)*(const unsigned char *)s1 - (int)*(const unsigned char *)s2;
}

void *memset(void *dest, int data, size_t size)
{
    uint8_t *d = dest;
    for (size_t i = 0; i < size; i++)
        d[i] = (uint8_t)data;
    return dest;
}

char *strchr(const char *s, int c)
{
    while (*s != '\0') {
        if (*s == (char)c) {
            return (char *)s;
        }
        s++;
    }
    if ((char)c == '\0') {
        return (char *)s;
    }
    return (void *)0;
}

char *strstr(const char *haystack, const char *needle)
{
    if (!*needle)
        return (char *)haystack;
    size_t length = strlen(needle);
    for (; *haystack; haystack++)
        if (*haystack == *needle && !strncmp(haystack, needle, length))
            return (char *)haystack;
    return (void *)0;
}

char *strrchr(const char *s, int c)
{
    const char *last = (void *)0;
    char ch = (char)c;
    while (*s) {
        if (*s == ch) {
            last = s;
        }
        ++s;
    }
    if (ch == '\0') {
        return (char *)s;
    }
    return (char *)last;
}

char *strtok_r(char *str, const char *delim, char **saveptr)
{
    char *token_start;
    const char *d;

    if (str == (void *)0)
        str = *saveptr;
    while (*str != '\0') {
        int is_delim = 0;
        for (d = delim; *d != '\0'; d++) {
            if (*str == *d) {
                is_delim = 1;
                break;
            }
        }
        if (!is_delim)
            break;
        str++;
    }
    if (*str == '\0') {
        *saveptr = str;
        return (void *)0;
    }
    token_start = str;
    while (*str != '\0') {
        int is_delim = 0;
        for (d = delim; *d != '\0'; d++) {
            if (*str == *d) {
                is_delim = 1;
                break;
            }
        }
        if (is_delim)
            break;
        str++;
    }
    if (*str != '\0') {
        *str = '\0';
        *saveptr = str + 1;
    } else {
        *saveptr = str;
    }

    return token_start;
}

int strncmp(const char *s1, const char *s2, size_t n)
{
    while (n-- > 0) {
        if (*s1 != *s2)
            return (*(unsigned char *)s1 - *(unsigned char *)s2);
        if (*s1 == '\0')
            return 0;
        ++s1;
        ++s2;
    }
    return 0;
}
