#ifndef OS_SHELL_READLINE_H
#define OS_SHELL_READLINE_H

#include <stddef.h>

#define SHELL_HISTORY_LIMIT 16

typedef struct shell_history {
    char *items[SHELL_HISTORY_LIMIT];
    unsigned int count;
} shell_history_t;

/* Returns an INPUT_LINE_* result; the terminal is canonical on return. */
int shell_readline(int fd, const char *prompt, char *buffer, size_t capacity,
                   shell_history_t *history);
void shell_history_free(shell_history_t *history);

#endif
