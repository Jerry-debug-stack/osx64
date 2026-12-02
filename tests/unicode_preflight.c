/* Read-only pre-deployment scan. Build for the old system and run before
 * replacing its kernel, so malformed on-disk names can still be reported. */
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "uutf8.h"

static unsigned int problems;

static void report_name(const char *parent, const char *name, size_t length)
{
    fprintf(stderr, "%s/<", parent);
    for (size_t i = 0; i < length; i++)
        fprintf(stderr, "%02x", (unsigned char)name[i]);
    fputs(">: invalid UTF-8 name\n", stderr);
    problems++;
}

static void scan(const char *path, unsigned int depth)
{
    if (depth > 128) {
        fprintf(stderr, "%s: directory nesting limit\n", path);
        problems++;
        return;
    }
    DIR *dir = opendir(path);
    if (!dir) {
        fprintf(stderr, "%s: cannot open directory (errno %d)\n", path, errno);
        problems++;
        return;
    }
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno) {
                fprintf(stderr, "%s: directory read failed (errno %d)\n",
                        path, errno);
                problems++;
            }
            break;
        }
        const char *name = entry->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
        size_t length = strlen(name);
        if (length > 255 || !os_utf8_valid(name, length)) {
            report_name(path, name, length);
            continue;
        }
        char child[PATH_MAX];
        size_t base = strlen(path);
        if (base + 1 + length >= sizeof(child)) {
            fprintf(stderr, "%s/%s: path too long\n", path, name);
            problems++;
            continue;
        }
        memcpy(child, path, base);
        child[base] = '/';
        memcpy(child + base + 1, name, length + 1);
        struct stat st;
        if (lstat(child, &st) < 0) {
            fprintf(stderr, "%s: lstat failed (errno %d)\n", child, errno);
            problems++;
        } else if (S_ISDIR(st.st_mode)) {
            scan(child, depth + 1);
        }
    }
    closedir(dir);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fputs("usage: unicode_preflight DIR...\n", stderr);
        return 2;
    }
    for (int i = 1; i < argc; i++) scan(argv[i], 0);
    if (problems) {
        fprintf(stderr, "unicode preflight: %u problem(s)\n", problems);
        return 1;
    }
    puts("unicode preflight: clean");
    return 0;
}
