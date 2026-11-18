#ifndef OS_POSIX_STDIO_H
#define OS_POSIX_STDIO_H

#include <stddef.h>
#include <stdarg.h>
#include <sys/types.h>

#define EOF (-1)
#define BUFSIZ 4096

typedef struct os_posix_file FILE;
extern FILE *stdin;
extern FILE *stdout;
extern FILE *stderr;

FILE *fopen(const char *path, const char *mode);
int fclose(FILE *stream);
int fflush(FILE *stream);
int ferror(FILE *stream);
int fgetc(FILE *stream);
int fputc(int character, FILE *stream);
int putchar(int character);
int fputs(const char *text, FILE *stream);
size_t fwrite(const void *ptr, size_t size, size_t count, FILE *stream);
ssize_t getline(char **line, size_t *capacity, FILE *stream);
int vfprintf(FILE *stream, const char *format, va_list args);
int fprintf(FILE *stream, const char *format, ...);
int printf(const char *format, ...);

#endif
