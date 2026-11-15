#ifndef SHELL_PATH_H
#define SHELL_PATH_H

#include <stddef.h>

#define SHELL_PATH_DEFAULT "/root/os"
#define SHELL_PATH_MAX_DIRS 8
#define SHELL_PATH_DIR_BYTES 256
#define SHELL_PATH_CONFIG_BYTES 2048

typedef struct shell_path {
    unsigned int count;
    char dirs[SHELL_PATH_MAX_DIRS][SHELL_PATH_DIR_BYTES];
} shell_path_t;

void shell_path_init(void);
const char *shell_path_config(void);
void shell_path_default(shell_path_t *path);
int shell_path_parse(const char *data, size_t length, shell_path_t *path);
int shell_path_load(shell_path_t *path);
/* 0 = resolved, -1 = not found, -2 = resulting path too long. */
int shell_path_resolve(const shell_path_t *path, const char *command,
                       char *result, size_t result_size);

#endif
