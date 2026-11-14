#ifndef OS_SHELL_PARSE_H
#define OS_SHELL_PARSE_H

#include "exec_args.h"

#define SHELL_INPUT_MAX 1024
#define SHELL_MAX_COMMANDS 16
#define SHELL_MAX_ARGS (EXEC_MAX_ARGS + 1)

typedef struct shell_command {
    char *argv[SHELL_MAX_ARGS];
    int argc;
    char *input;
    char *output;
    int append;
    /* Separator following this command: 0, ';', or '|'. */
    char separator;
} shell_command_t;

typedef struct shell_line {
    shell_command_t commands[SHELL_MAX_COMMANDS];
    int count;
    char storage[SHELL_INPUT_MAX + 1];
    unsigned int used;
} shell_line_t;

/* Pointers in commands refer to storage and live until the next parse. */
int shell_parse(const char *input, shell_line_t *line);

#endif
