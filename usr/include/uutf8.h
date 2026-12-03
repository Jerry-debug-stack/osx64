#ifndef OS_UUTF8_H
#define OS_UUTF8_H

#include <stddef.h>
#include <stdint.h>

/* Strict UTF-8 decoder. A zero result means truncated or malformed input. */
static inline size_t os_utf8_decode(const unsigned char *s, size_t n, uint32_t *codepoint)
{
    if (!n)
        return 0;
    uint32_t c = s[0];
    if (c < 0x80) {
        if (codepoint)
            *codepoint = c;
        return 1;
    }
    size_t len;
    if (c >= 0xc2 && c <= 0xdf) {
        c &= 0x1f;
        len = 2;
    } else if (c >= 0xe0 && c <= 0xef) {
        c &= 0x0f;
        len = 3;
    } else if (c >= 0xf0 && c <= 0xf4) {
        c &= 0x07;
        len = 4;
    } else
        return 0;
    if (n < len)
        return 0;
    for (size_t i = 1; i < len; i++) {
        if ((s[i] & 0xc0) != 0x80)
            return 0;
        c = (c << 6) | (s[i] & 0x3f);
    }
    if ((len == 2 && c < 0x80) || (len == 3 && c < 0x800) || (len == 4 && c < 0x10000) ||
        (c >= 0xd800 && c <= 0xdfff) || c > 0x10ffff)
        return 0;
    if (codepoint)
        *codepoint = c;
    return len;
}

static inline int os_utf8_valid(const char *s, size_t n)
{
    for (size_t i = 0; i < n;) {
        size_t len = os_utf8_decode((const unsigned char *)s + i, n - i, NULL);
        if (!len || s[i] == '\0')
            return 0;
        i += len;
    }
    return 1;
}

static inline size_t os_utf8_prev(const char *s, size_t pos)
{
    size_t start = pos;
    while (start && (((unsigned char)s[start - 1] & 0xc0) == 0x80))
        start--;
    if (start)
        start--;
    return start;
}

#endif
