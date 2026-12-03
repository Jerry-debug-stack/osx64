#include "shell_parse.h"
#include "ustring.h"

#define TOK_END 0
#define TOK_WORD 1
#define TOK_IN 2
#define TOK_OUT 3
#define TOK_APPEND 4
#define TOK_PIPE 5
#define TOK_SEMI 6
#define TOK_AND 7
#define TOK_OR 8
#define TOK_BACKGROUND 9

static int whitespace(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static int operator(char c)
{
    return c == '<' || c == '>' || c == '|' || c == ';' || c == '&';
}

static int append_byte(shell_line_t *line, char byte)
{
    if (byte == SHELL_VAR_START || byte == SHELL_VAR_END || line->used >= sizeof(line->storage) - 1)
        return -1;
    line->storage[line->used++] = byte;
    return 0;
}

static int variable_first(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

static int variable_rest(char c)
{
    return variable_first(c) || (c >= '0' && c <= '9');
}

static int append_reference(shell_line_t *line, const char *name, size_t length)
{
    if (length + 2 >= sizeof(line->storage) - line->used)
        return -1;
    line->storage[line->used++] = SHELL_VAR_START;
    memcpy(line->storage + line->used, name, length);
    line->used += length;
    line->storage[line->used++] = SHELL_VAR_END;
    return 0;
}

static int append_dollar(const char **cursor, shell_line_t *line)
{
    const char *p = *cursor + 1;
    int braced = *p == '{';
    if (braced)
        p++;
    if (*p == '?') {
        if (braced && p[1] != '}')
            return -1;
        if (append_reference(line, p, 1) != 0)
            return -1;
        *cursor = p + 1 + braced;
        return 0;
    }
    if (*p >= '0' && *p <= '9') {
        const char *name = p++;
        if (braced) {
            while (*p >= '0' && *p <= '9')
                p++;
            if (*p != '}')
                return -1;
        }
        if (append_reference(line, name, (size_t)(p - name)) != 0)
            return -1;
        *cursor = p + braced;
        return 0;
    }
    if (!variable_first(*p)) {
        if (braced || append_byte(line, '$') != 0)
            return -1;
        (*cursor)++;
        return 0;
    }
    const char *name = p++;
    while (variable_rest(*p))
        p++;
    if (braced && *p != '}')
        return -1;
    if (append_reference(line, name, (size_t)(p - name)) != 0)
        return -1;
    *cursor = p + braced;
    return 0;
}

static int next_token(const char **cursor, shell_line_t *line, char **word)
{
    const char *p = *cursor;
    while (whitespace(*p))
        p++;
    if (!*p) {
        *cursor = p;
        return TOK_END;
    }
    if (*p == '<') {
        *cursor = p + 1;
        return TOK_IN;
    }
    if (*p == '&') {
        *cursor = p + (p[1] == '&' ? 2 : 1);
        return p[1] == '&' ? TOK_AND : TOK_BACKGROUND;
    }
    if (*p == '|') {
        *cursor = p + (p[1] == '|' ? 2 : 1);
        return p[1] == '|' ? TOK_OR : TOK_PIPE;
    }
    if (*p == ';') {
        *cursor = p + 1;
        return TOK_SEMI;
    }
    if (*p == '>') {
        *cursor = p + (p[1] == '>' ? 2 : 1);
        return p[1] == '>' ? TOK_APPEND : TOK_OUT;
    }
    unsigned int start = line->used;
    int started = 0;
    while (*p && !whitespace(*p) && !operator(*p)) {
        if (*p == '\'' || *p == '"') {
            char quote = *p++;
            started = 1;
            while (*p && *p != quote) {
                int escaped = 0;
                if (quote == '"' && *p == '\\') {
                    p++;
                    if (!*p)
                        return -1;
                    escaped = 1;
                }
                if (quote == '"' && *p == '$' && !escaped) {
                    if (append_dollar(&p, line) != 0)
                        return -1;
                } else if (append_byte(line, *p++) != 0) {
                    return -1;
                }
            }
            if (*p != quote)
                return -1;
            p++;
        } else {
            int escaped = 0;
            if (*p == '\\') {
                p++;
                if (!*p)
                    return -1;
                escaped = 1;
            }
            if (*p == '$' && !escaped) {
                if (append_dollar(&p, line) != 0)
                    return -1;
            } else if (append_byte(line, *p++) != 0) {
                return -1;
            }
            started = 1;
        }
    }
    if (!started || line->used >= sizeof(line->storage))
        return -1;
    line->storage[line->used++] = '\0';
    *word = line->storage + start;
    *cursor = p;
    return TOK_WORD;
}

int shell_parse(const char *input, shell_line_t *line)
{
    if (!input || !line)
        return -1;
    memset(line, 0, sizeof(*line));
    const char *cursor = input;
    char *word = 0;
    int token = next_token(&cursor, line, &word);
    if (token < 0)
        return -1;
    if (token == TOK_END)
        return 0;
    while (line->count < SHELL_MAX_COMMANDS) {
        shell_command_t *command = &line->commands[line->count];
        if (token == TOK_WORD) {
            if (command->argc >= SHELL_MAX_ARGS - 1)
                return -1;
            command->argv[command->argc++] = word;
        } else if (token == TOK_IN || token == TOK_OUT || token == TOK_APPEND) {
            int redirect = token;
            token = next_token(&cursor, line, &word);
            if (token != TOK_WORD)
                return -1;
            if (redirect == TOK_IN) {
                if (command->input)
                    return -1;
                command->input = word;
            } else {
                if (command->output)
                    return -1;
                command->output = word;
                command->append = redirect == TOK_APPEND;
            }
        } else if (token == TOK_PIPE || token == TOK_SEMI || token == TOK_AND || token == TOK_OR ||
                   token == TOK_BACKGROUND || token == TOK_END) {
            if (!command->argc)
                return -1;
            command->separator = token == TOK_PIPE         ? SHELL_SEP_PIPE
                                 : token == TOK_SEMI       ? SHELL_SEP_SEMI
                                 : token == TOK_AND        ? SHELL_SEP_AND
                                 : token == TOK_OR         ? SHELL_SEP_OR
                                 : token == TOK_BACKGROUND ? SHELL_SEP_BACKGROUND
                                                           : SHELL_SEP_END;
            line->count++;
            if (token == TOK_END)
                return 0;
            token = next_token(&cursor, line, &word);
            if (token < 0 || (token == TOK_END && command->separator != SHELL_SEP_SEMI &&
                              command->separator != SHELL_SEP_BACKGROUND))
                return -1;
            if (token == TOK_END)
                return 0; /* trailing semicolon */
            continue;
        } else {
            return -1;
        }
        token = next_token(&cursor, line, &word);
        if (token < 0)
            return -1;
    }
    return -1;
}
