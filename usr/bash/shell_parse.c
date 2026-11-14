#include "shell_parse.h"
#include "ustring.h"

#define TOK_END 0
#define TOK_WORD 1
#define TOK_IN 2
#define TOK_OUT 3
#define TOK_APPEND 4
#define TOK_PIPE 5
#define TOK_SEMI 6

static int whitespace(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static int operator(char c)
{
    return c == '<' || c == '>' || c == '|' || c == ';' || c == '&';
}

static int next_token(const char **cursor, shell_line_t *line, char **word)
{
    const char *p = *cursor;
    while (whitespace(*p)) p++;
    if (!*p) { *cursor = p; return TOK_END; }
    if (*p == '<') { *cursor = p + 1; return TOK_IN; }
    if (*p == '&') return -1;
    if (*p == '|') { *cursor = p + 1; return TOK_PIPE; }
    if (*p == ';') { *cursor = p + 1; return TOK_SEMI; }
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
                if (quote == '"' && *p == '\\') {
                    p++;
                    if (!*p) return -1;
                }
                if (line->used >= SHELL_INPUT_MAX) return -1;
                line->storage[line->used++] = *p++;
            }
            if (*p != quote) return -1;
            p++;
        } else {
            if (*p == '\\') {
                p++;
                if (!*p) return -1;
            }
            if (line->used >= SHELL_INPUT_MAX) return -1;
            line->storage[line->used++] = *p++;
            started = 1;
        }
    }
    if (!started || line->used >= sizeof(line->storage)) return -1;
    line->storage[line->used++] = '\0';
    *word = line->storage + start;
    *cursor = p;
    return TOK_WORD;
}

int shell_parse(const char *input, shell_line_t *line)
{
    if (!input || !line) return -1;
    memset(line, 0, sizeof(*line));
    const char *cursor = input;
    char *word = 0;
    int token = next_token(&cursor, line, &word);
    if (token < 0) return -1;
    if (token == TOK_END) return 0;
    while (line->count < SHELL_MAX_COMMANDS) {
        shell_command_t *command = &line->commands[line->count];
        if (token == TOK_WORD) {
            if (command->argc >= SHELL_MAX_ARGS - 1) return -1;
            command->argv[command->argc++] = word;
        } else if (token == TOK_IN || token == TOK_OUT || token == TOK_APPEND) {
            int redirect = token;
            token = next_token(&cursor, line, &word);
            if (token != TOK_WORD) return -1;
            if (redirect == TOK_IN) {
                if (command->input) return -1;
                command->input = word;
            } else {
                if (command->output) return -1;
                command->output = word;
                command->append = redirect == TOK_APPEND;
            }
        } else if (token == TOK_PIPE || token == TOK_SEMI || token == TOK_END) {
            if (!command->argc) return -1;
            command->separator = token == TOK_PIPE ? '|' :
                                 token == TOK_SEMI ? ';' : 0;
            line->count++;
            if (token == TOK_END) return 0;
            token = next_token(&cursor, line, &word);
            if (token < 0 || (token == TOK_END && command->separator == '|'))
                return -1;
            if (token == TOK_END) return 0; /* trailing semicolon */
            continue;
        } else {
            return -1;
        }
        token = next_token(&cursor, line, &word);
        if (token < 0) return -1;
    }
    return -1;
}
