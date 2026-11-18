#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Input is buffered; output goes straight to the descriptor so diagnostics
 * and process exit do not silently discard a pending userspace buffer. */
struct os_posix_file {
    int fd;
    int error;
    int eof;
    int owned;
    size_t position;
    size_t available;
    unsigned char buffer[BUFSIZ];
};

static FILE standard_input = { .fd = 0 };
static FILE standard_output = { .fd = 1 };
static FILE standard_error = { .fd = 2 };
FILE *stdin = &standard_input;
FILE *stdout = &standard_output;
FILE *stderr = &standard_error;

FILE *fopen(const char *path, const char *mode)
{
    if (!path || !mode || !*mode) { errno = EINVAL; return NULL; }
    int flags;
    if (mode[0] == 'r') flags = O_RDONLY;
    else if (mode[0] == 'w') flags = O_WRONLY | O_CREAT | O_TRUNC;
    else if (mode[0] == 'a') flags = O_WRONLY | O_CREAT | O_APPEND;
    else { errno = EINVAL; return NULL; }
    if (mode[1] != '\0' && !(mode[1] == 'b' && mode[2] == '\0')) {
        errno = EINVAL;
        return NULL;
    }
    int fd = open(path, flags, 0666);
    if (fd < 0) return NULL;
    FILE *stream = calloc(1, sizeof(*stream));
    if (!stream) { close(fd); errno = ENOMEM; return NULL; }
    stream->fd = fd;
    stream->owned = 1;
    return stream;
}

int fclose(FILE *stream)
{
    if (!stream) { errno = EINVAL; return EOF; }
    int result = close(stream->fd);
    if (stream->owned) free(stream);
    return result;
}

int fflush(FILE *stream)
{
    (void)stream;
    return 0;
}

int ferror(FILE *stream)
{
    return stream ? stream->error : 1;
}

int fgetc(FILE *stream)
{
    if (!stream) { errno = EINVAL; return EOF; }
    if (stream->position == stream->available) {
        if (stream->eof) return EOF;
        ssize_t count;
        do {
            count = read(stream->fd, stream->buffer, sizeof(stream->buffer));
        } while (count < 0 && errno == EINTR);
        if (count < 0) { stream->error = 1; return EOF; }
        if (!count) { stream->eof = 1; return EOF; }
        stream->position = 0;
        stream->available = (size_t)count;
    }
    return stream->buffer[stream->position++];
}

size_t fwrite(const void *ptr, size_t size, size_t count, FILE *stream)
{
    if (!stream || (size && count > SIZE_MAX / size)) {
        errno = EINVAL;
        if (stream) stream->error = 1;
        return 0;
    }
    if (!size || !count) return count;
    const unsigned char *bytes = ptr;
    size_t total = size * count, written = 0;
    while (written < total) {
        ssize_t result = write(stream->fd, bytes + written, total - written);
        if (result < 0 && errno == EINTR) continue;
        if (result <= 0) {
            if (result == 0) errno = EIO;
            stream->error = 1;
            break;
        }
        written += (size_t)result;
    }
    return written / size;
}

int fputc(int character, FILE *stream)
{
    unsigned char byte = (unsigned char)character;
    return fwrite(&byte, 1, 1, stream) == 1 ? byte : EOF;
}

int putchar(int character) { return fputc(character, stdout); }

int fputs(const char *text, FILE *stream)
{
    size_t length = strlen(text);
    return fwrite(text, 1, length, stream) == length ? 0 : EOF;
}

ssize_t getline(char **line, size_t *capacity, FILE *stream)
{
    if (!line || !capacity || !stream) { errno = EINVAL; return -1; }
    size_t length = 0;
    for (;;) {
        int character = fgetc(stream);
        if (character == EOF) break;
        if (length + 1 >= *capacity) {
            size_t next = *capacity ? *capacity * 2 : 128;
            if (next <= *capacity || next > (size_t)INT64_MAX) {
                errno = EOVERFLOW;
                stream->error = 1;
                return -1;
            }
            char *larger = realloc(*line, next);
            if (!larger) { errno = ENOMEM; stream->error = 1; return -1; }
            *line = larger;
            *capacity = next;
        }
        (*line)[length++] = (char)character;
        if (character == '\n') break;
    }
    if (!length) return -1;
    (*line)[length] = '\0';
    return (ssize_t)length;
}

static int emit(FILE *stream, const char *bytes, size_t count)
{
    return fwrite(bytes, 1, count, stream) == count ? (int)count : -1;
}

static int number(FILE *stream, uint64_t value, int negative)
{
    char digits[32];
    size_t length = 0;
    do { digits[length++] = '0' + value % 10; value /= 10; } while (value);
    if (negative) digits[length++] = '-';
    for (size_t i = 0; i < length / 2; i++) {
        char tmp = digits[i];
        digits[i] = digits[length - i - 1];
        digits[length - i - 1] = tmp;
    }
    return emit(stream, digits, length);
}

/* Deliberately small: the converted utilities use strings, chars, and decimal
 * integers. Unsupported conversions fail visibly instead of printing garbage. */
int vfprintf(FILE *stream, const char *format, va_list args)
{
    int total = 0;
    while (*format) {
        if (*format != '%') {
            const char *start = format;
            while (*format && *format != '%') format++;
            int n = emit(stream, start, (size_t)(format - start));
            if (n < 0) return -1;
            total += n;
            continue;
        }
        format++;
        int sized = 0;
        if (*format == 'z' || *format == 'l') { sized = *format; format++; }
        int n;
        if (*format == 's' && !sized) {
            const char *s = va_arg(args, const char *);
            if (!s) s = "(null)";
            n = emit(stream, s, strlen(s));
        } else if (*format == 'c' && !sized) {
            char c = (char)va_arg(args, int);
            n = emit(stream, &c, 1);
        } else if (*format == '%' && !sized) {
            n = emit(stream, "%", 1);
        } else if (*format == 'u') {
            uint64_t value = sized == 'z' ? va_arg(args, size_t) :
                             sized == 'l' ? va_arg(args, unsigned long) :
                                            va_arg(args, unsigned);
            n = number(stream, value, 0);
        } else if (*format == 'd') {
            int64_t value = sized == 'z' ? va_arg(args, ssize_t) :
                            sized == 'l' ? va_arg(args, long) :
                                           va_arg(args, int);
            n = number(stream, value < 0 ? (uint64_t)(-(value + 1)) + 1 :
                                                 (uint64_t)value, value < 0);
        } else {
            errno = EINVAL;
            stream->error = 1;
            return -1;
        }
        if (n < 0) return -1;
        total += n;
        format++;
    }
    return total;
}

int fprintf(FILE *stream, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int result = vfprintf(stream, format, args);
    va_end(args);
    return result;
}

int printf(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int result = vfprintf(stdout, format, args);
    va_end(args);
    return result;
}
