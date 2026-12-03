#ifndef OS_SHELL_PARSE_H
#define OS_SHELL_PARSE_H

#include <stddef.h>
#include "exec_args.h"

#define SHELL_INPUT_MAX 1024
#define SHELL_COMMAND_MAX 4096
#define SHELL_EXPANDED_MAX 8192
#define SHELL_MAX_COMMANDS 16
#define SHELL_MAX_ARGS (EXEC_MAX_ARGS + 1)
#define SHELL_VAR_START '\001'
#define SHELL_VAR_END '\002'

enum shell_separator {
    SHELL_SEP_END = 0,
    SHELL_SEP_PIPE,
    SHELL_SEP_SEMI,
    SHELL_SEP_AND,
    SHELL_SEP_OR,
    SHELL_SEP_BACKGROUND,
};

typedef struct shell_command {
    char *argv[SHELL_MAX_ARGS];
    int argc;
    char *input;
    char *output;
    int append;
    int separator;
} shell_command_t;

typedef struct shell_line {
    /* Parsed tokens point into storage for this physical line. */
    shell_command_t commands[SHELL_MAX_COMMANDS];
    int count;
    /* The lexer records variable references for expansion during execution. */
    char storage[SHELL_COMMAND_MAX * 2 + 1];
    unsigned int used;
    /* Expansion gets separate storage so the original parse stays valid. */
    shell_command_t expanded_commands[SHELL_MAX_COMMANDS];
    char expanded_storage[SHELL_EXPANDED_MAX];
    size_t expanded_used;
} shell_line_t;

/* Pointers in commands refer to storage and live until the next parse. */
int shell_parse(const char *input, shell_line_t *line);

#endif
