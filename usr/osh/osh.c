#include "sysapi.h"
#include "exec_args.h"
#include "uconst.h"
#include "mem.h"
#include "uprintf.h"
#include "ustring.h"
#include "shell_path.h"
#include "uinput.h"
#include "shell_parse.h"
#include "shell_readline.h"
#include "uenv.h"
#include "uio.h"
#include "usignal.h"

typedef struct shell_function {
    char *name;
    int (*func)(char *argv[], int length);
} shell_function_t;

static int osh_cd(char *argv[], int length);
static int osh_setname(char *argv[], int length);
static int osh_exit(UNUSED char *argv[], int length);
static int osh_path(char *argv[], int length);
static int osh_echo(char *argv[], int length);
static int osh_pwd(char *argv[], int length);
static int osh_ll(char *argv[], int length);
static int osh_jobs(char *argv[], int length);
static int osh_wait(char *argv[], int length);
static int osh_kill(char *argv[], int length);

static shell_function_t functions[] = {
    {"cd", osh_cd},     {"setname", osh_setname}, {"exit", osh_exit},    {"path", osh_path},
    {"echo", osh_echo}, {"pwd", osh_pwd},         {"ll", osh_ll},        {"jobs", osh_jobs},
    {"wait", osh_wait}, {"kill", osh_kill},       {(void *)0, (void *)0}};

static int run_line(shell_line_t *line, int previous_status);
static int run_pipeline(shell_command_t *commands, int count, int background);

static const char *exec_failure_text(int result)
{
    switch (result) {
        case OS_ERR_INVALID:
            return "invalid executable path";
        case OS_ERR_BAD_ADDRESS:
            return "invalid executable arguments";
        case OS_ERR_NO_MEMORY:
            return "out of memory";
        case OS_ERR_BAD_FORMAT:
            return "invalid executable format";
        case OS_ERR_NOT_FOUND:
            return "executable not found";
        case OS_ERR_NOT_DIR:
            return "executable path is not a directory";
        case OS_ERR_TOO_LARGE:
            return "executable path or arguments too long";
        case OS_ERR_IO:
            return "cannot read executable";
        default:
            return "unknown execution error";
    }
}

char *non_argv[] = {0};
char name[64];
static shell_path_t command_path;
static int shell_interactive;
static int shell_pgid;
static int shell_errexit;
static const char *shell_positionals[EXEC_MAX_ARGS + 1];

static void shell_sigint(UNUSED int signum)
{
}

/* A physical line is complete only when quoting, escaping and a trailing
 * operator allow it.  Backslash-newline is removed; quoted newlines remain
 * part of the argument. */
static int command_continuation(const char *text)
{
    char quote = 0;
    int escaped = 0;
    char trailing_operator = 0;
    int trailing_pair = 0;
    int adjacent_operator = 0;
    for (const char *p = text; *p; p++) {
        char c = *p;
        if (escaped) {
            escaped = 0;
            trailing_operator = 0;
            adjacent_operator = 0;
        } else if (c == '\\' && quote != '\'') {
            escaped = 1;
            adjacent_operator = 0;
        } else if (quote) {
            if (c == quote) {
                quote = 0;
                trailing_operator = 0;
            }
            adjacent_operator = 0;
        } else if (c == '\'' || c == '"') {
            quote = c;
            trailing_operator = 0;
            adjacent_operator = 0;
        } else if (c == '|' || c == '<' || c == '>' || c == '&') {
            trailing_pair = adjacent_operator && c == trailing_operator;
            trailing_operator = c;
            adjacent_operator = 1;
        } else if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            trailing_operator = 0;
            trailing_pair = 0;
            adjacent_operator = 0;
        } else {
            adjacent_operator = 0;
        }
    }
    if (escaped)
        return 2;
    if (quote || trailing_operator == '|' || trailing_operator == '<' || trailing_operator == '>' ||
        (trailing_operator == '&' && trailing_pair))
        return 1;
    return 0;
}

#define SHELL_MAX_JOBS 16
typedef struct shell_job {
    /* One pipeline's child identities and completion status. */
    int id;
    int count;
    int pids[SHELL_MAX_COMMANDS];
    unsigned char done[SHELL_MAX_COMMANDS];
    int last_status;
} shell_job_t;

static shell_job_t jobs[SHELL_MAX_JOBS];
static int next_job_id = 1;

static int job_finished(const shell_job_t *job)
{
    for (int i = 0; i < job->count; i++)
        if (!job->done[i])
            return 0;
    return 1;
}

static void reap_jobs(void)
{
    for (int j = 0; j < SHELL_MAX_JOBS; j++) {
        shell_job_t *job = &jobs[j];
        if (!job->id)
            continue;
        for (int i = 0; i < job->count; i++) {
            if (job->done[i])
                continue;
            int status = 1;
            int pid = waitpid_nonblock(job->pids[i], &status);
            if (pid == 0)
                continue;
            job->done[i] = 1;
            if (i == job->count - 1)
                job->last_status = pid < 0 ? 1 : status;
        }
    }
}

static int export_path(void)
{
    char value[SHELL_PATH_CONFIG_BYTES + 1];
    size_t used = 0;
    for (unsigned i = 0; i < command_path.count; i++) {
        const char *dir = command_path.dirs[i];
        size_t length = strlen(dir);
        if (used + length + (i != 0) >= sizeof(value))
            return -1;
        if (i)
            value[used++] = ':';
        memcpy(value + used, dir, length);
        used += length;
    }
    value[used] = 0;
    return setenv("PATH", value, 1);
}

static int import_path(const char *value, shell_path_t *path)
{
    if (!value || strlen(value) + 5 > SHELL_PATH_CONFIG_BYTES)
        return -1;
    char line[SHELL_PATH_CONFIG_BYTES + 1] = "PATH=";
    strcpy(line + 5, value);
    return shell_path_parse(line, strlen(line), path);
}

/* Positional parameters belong to this shell invocation, not environ: a
 * child script with no arguments must not inherit its caller's $1, $2, ... */
static void set_positionals(const char *zero, char *const args[])
{
    shell_positionals[0] = zero;
    for (unsigned i = 1; i <= EXEC_MAX_ARGS && args && args[i - 1]; i++)
        shell_positionals[i] = args[i - 1];
}

int main(char *argv[])
{
    name[0] = 0;
    int argi = 0;
    char *command = NULL;
    char *script = NULL;
    char **script_args = NULL;

    while (argv && argv[argi] && argv[argi][0] == '-' && argv[argi][1]) {
        if (strcmp(argv[argi], "-e") == 0) {
            shell_errexit = 1;
            argi++;
            continue;
        }
        if (strcmp(argv[argi], "-c") == 0) {
            if (!argv[argi + 1]) {
                dprintf(2, "osh: -c requires a command\n");
                exit(2);
            }
            command = argv[argi + 1];
            argi += 2;
            script_args = &argv[argi];
            break;
        }
        break;
    }

    if (!command) {
        script = argv ? argv[argi] : NULL;
        if (script)
            script_args = &argv[argi + 1];
    }
    if (command && script_args && script_args[0])
        set_positionals(script_args[0], script_args + 1);
    else
        set_positionals(script ? script : "osh", script_args);

    int script_fd = -1;
    int input_fd = 0;
    if (command) {
        int pipefd[2];
        if (pipe(pipefd) != 0) {
            dprintf(2, "osh: cannot create command pipe\n");
            exit(1);
        }
        size_t length = strlen(command);
        if (u_write_all(pipefd[1], command, length) != (ssize_t)length) {
            close(pipefd[0]);
            close(pipefd[1]);
            dprintf(2, "osh: cannot write command\n");
            exit(1);
        }
        close(pipefd[1]);
        script_fd = input_fd = pipefd[0];
    } else if (script) {
        script_fd = open(script, O_RDONLY, 0);
        if (script_fd < 0) {
            dprintf(2, "osh: cannot open script: %s\n", script);
            exit(1);
        }
        input_fd = script_fd;
    }

    stat_t input_stat;
    if (fstat(input_fd, &input_stat) < 0) {
        dprintf(2, "osh: cannot inspect input\n");
        exit(1);
    }
    int interactive = script_fd < 0 && (input_stat.mode & S_IFMT) == S_IFCHR;
    shell_interactive = interactive;
    if (interactive) {
        if (setpgid(0, 0) != 0 || (shell_pgid = getpgrp()) <= 0 ||
            tcsetpgrp(input_fd, shell_pgid) != 0 ||
            signal(SIGINT, shell_sigint) == (signal_handler_t)-1) {
            dprintf(2, "osh: terminal signal setup failed\n");
            exit(1);
        }
    }
    char *buffer = malloc(SHELL_INPUT_MAX);
    char *pending = malloc(SHELL_COMMAND_MAX);
    char *path = interactive ? malloc(256) : NULL;
    char *prompt = interactive ? malloc(512) : NULL;
    shell_line_t *line = malloc(sizeof(*line));
    if (!buffer || !pending || !line || (interactive && (!path || !prompt))) {
        dprintf(2, "osh: out of memory\n");
        exit(1);
    }
    shell_path_init();
    shell_path_default(&command_path);
    const char *inherited_path = getenv("PATH");
    if (inherited_path) {
        if (import_path(inherited_path, &command_path) != 0)
            dprintf(2, "osh: inherited PATH invalid; using default\n");
    } else if (shell_path_load(&command_path) != 0) {
        dprintf(2, "osh: settings unavailable; using default PATH\n");
    }
    if (export_path() != 0)
        dprintf(2, "osh: could not export PATH\n");
    input_line_reader_t reader = {
        .fd = input_fd,
        /* A child command may read the same redirected fd 0. */
        .read_size = input_fd == 0 && !interactive ? 1 : 0,
    };
    int last_status = 0;
    size_t pending_length = 0;
    int continuation = 0;
    shell_history_t history = {0};
    while (1) {
        reap_jobs();
        if (interactive) {
            if (getcwd(path, 256) < 0)
                path[0] = '\0';
            if (continuation)
                strcpy(prompt, "> ");
            else
                u_format(prompt, 512, "[root %s %s]$", &name[0], path);
        }
        int ret = interactive ? shell_readline(input_fd, prompt, buffer, SHELL_INPUT_MAX, &history)
                              : input_line_next(&reader, buffer, SHELL_INPUT_MAX);
        if (ret == INPUT_LINE_EOF) {
            if (pending_length || continuation) {
                dprintf(2, "osh: incomplete command at end of input\n");
                last_status = 1;
            }
            break;
        }
        if (ret == INPUT_LINE_INTERRUPTED) {
            printf("\n");
            last_status = 128 + SIGINT;
            pending_length = 0;
            continuation = 0;
            continue;
        }
        if (ret == INPUT_LINE_ERROR) {
            dprintf(2, "osh: input read failed\n");
            last_status = 1;
            break;
        }
        if (ret == INPUT_LINE_INVALID) {
            dprintf(2, "osh: input line too long or contains NUL\n");
            last_status = 1;
            pending_length = 0;
            continuation = 0;
            continue;
        }
        if (ret == INPUT_LINE_TTY_OVERFLOW) {
            dprintf(2, "osh: terminal input overflow or line too long\n");
            last_status = 1;
            pending_length = 0;
            continuation = 0;
            continue;
        }
        size_t length = strlen(buffer);
        if (pending_length + length + 2 > SHELL_COMMAND_MAX) {
            dprintf(2, "osh: command too long\n");
            last_status = 1;
            pending_length = 0;
            continuation = 0;
            continue;
        }
        if (pending_length && continuation == 1)
            pending[pending_length++] = '\n';
        memcpy(pending + pending_length, buffer, length + 1);
        pending_length += length;
        continuation = command_continuation(pending);
        if (continuation == 2) {
            pending[--pending_length] = 0;
            continue;
        }
        if (continuation)
            continue;
        const char *first = pending;
        while (*first == ' ' || *first == '\t')
            first++;
        if (!*first || *first == '#') {
            pending_length = 0;
            continue;
        }
        ret = shell_parse(pending, line);
        pending_length = 0;
        if (ret == -1) {
            dprintf(2, "osh: syntax error\n");
            last_status = 1;
        } else {
            last_status = run_line(line, last_status);
            if (shell_errexit && last_status != 0)
                break;
        }
    }
    if (script_fd >= 0)
        close(script_fd);
    free(path);
    free(prompt);
    shell_history_free(&history);
    free(line);
    free(buffer);
    free(pending);
    exit(last_status);
}

static shell_function_t *find_builtin(const char *name)
{
    for (int i = 0; functions[i].name; i++)
        if (strcmp(name, functions[i].name) == 0)
            return &functions[i];
    return NULL;
}

static int apply_redirections(const shell_command_t *command)
{
    if (command->input) {
        int fd = open(command->input, O_RDONLY, 0);
        if (fd < 0 || dup2(fd, 0) < 0) {
            if (fd >= 0)
                close(fd);
            dprintf(2, "osh: cannot open input: %s\n", command->input);
            return -1;
        }
        close(fd);
    }
    if (command->output) {
        int flags = O_WRONLY | O_CREAT | (command->append ? O_APPEND : O_TRUNC);
        int fd = open(command->output, flags, 0644);
        if (fd < 0 || dup2(fd, 1) < 0) {
            if (fd >= 0)
                close(fd);
            dprintf(2, "osh: cannot open output: %s\n", command->output);
            return -1;
        }
        close(fd);
    }
    return 0;
}

static int run_builtin_parent(shell_command_t *command, shell_function_t *builtin)
{
    if (!command->input && !command->output)
        return builtin->func(command->argv + 1, command->argc - 1);
    int saved_in = dup(0);
    int saved_out = dup(1);
    if (saved_in < 0 || saved_out < 0) {
        if (saved_in >= 0)
            close(saved_in);
        if (saved_out >= 0)
            close(saved_out);
        return -1;
    }
    int ret = -1;
    if (apply_redirections(command) == 0)
        ret = builtin->func(command->argv + 1, command->argc - 1);
    /* Restore even if the second redirection failed after changing stdin. */
    dup2(saved_in, 0);
    dup2(saved_out, 1);
    close(saved_in);
    close(saved_out);
    return ret;
}

/* A single assignment changes the shell environment. In a pipeline it runs
 * in the already-forked child, just like any other command in that pipeline. */
static int run_assignment(shell_command_t *command, int update_command_path)
{
    if (command->argc != 1 || command->input || command->output)
        return -1;
    char *word = command->argv[0];
    char *equals = strchr(word, '=');
    if (!equals || equals == word)
        return -1;
    for (char *p = word; p < equals; p++) {
        int letter = (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || *p == '_';
        int digit = *p >= '0' && *p <= '9';
        if (!letter && (p == word || !digit))
            return -1;
    }
    *equals = 0;
    shell_path_t new_path;
    int is_path = strcmp(word, "PATH") == 0;
    int result = 0;
    if (is_path && update_command_path && import_path(equals + 1, &new_path) != 0)
        result = 1;
    else if (setenv(word, equals + 1, 1) != 0)
        result = 1;
    else if (is_path && update_command_path)
        command_path = new_path;
    *equals = '=';
    return result;
}

static int run_pipeline(shell_command_t *commands, int count, int background)
{
    if (!background && count == 1) {
        int assignment = run_assignment(&commands[0], 1);
        if (assignment >= 0)
            return assignment;
        shell_function_t *builtin = find_builtin(commands[0].argv[0]);
        if (builtin)
            return run_builtin_parent(&commands[0], builtin);
    }
    int pids[SHELL_MAX_COMMANDS];
    int started = 0;
    int previous_read = -1;
    int result = 0;
    int job_slot = -1;
    if (background) {
        reap_jobs();
        for (int i = 0; i < SHELL_MAX_JOBS; i++)
            if (!jobs[i].id) {
                job_slot = i;
                break;
            }
        if (job_slot < 0)
            for (int i = 0; i < SHELL_MAX_JOBS; i++)
                if (job_finished(&jobs[i])) {
                    job_slot = i;
                    break;
                }
        if (job_slot < 0) {
            printf("shell: too many background jobs\n");
            return 1;
        }
    }
    for (int i = 0; i < count; i++) {
        int next[2] = {-1, -1};
        if (i + 1 < count && pipe(next) < 0) {
            dprintf(2, "osh: pipe failed\n");
            result = 1;
            break;
        }
        int pid = fork();
        if (pid == 0) {
            signal(SIGINT, SIG_DFL);
            setpgid(0, i == 0 ? 0 : pids[0]);
            if (background && i == 0 && !commands[i].input) {
                int empty = open("/dev/null", O_RDONLY, 0);
                if (empty < 0 || dup2(empty, 0) < 0)
                    exit(1);
                if (empty != 0)
                    close(empty);
            }
            if (previous_read >= 0 && dup2(previous_read, 0) < 0)
                exit(1);
            if (next[1] >= 0 && dup2(next[1], 1) < 0)
                exit(1);
            if (previous_read >= 0)
                close(previous_read);
            if (next[0] >= 0)
                close(next[0]);
            if (next[1] >= 0)
                close(next[1]);
            if (apply_redirections(&commands[i]) < 0)
                exit(1);
            shell_function_t *builtin = find_builtin(commands[i].argv[0]);
            if (builtin)
                exit(builtin->func(commands[i].argv + 1, commands[i].argc - 1));
            int assignment = run_assignment(&commands[i], 0);
            if (assignment >= 0)
                exit(assignment);
            char resolved[USER_PATH_MAX_BYTES];
            int found =
                shell_path_resolve(&command_path, commands[i].argv[0], resolved, sizeof(resolved));
            if (found != 0) {
                printf(found == -2 ? "shell: command path too long: %s\n"
                                   : "shell: command not found: %s\n",
                       commands[i].argv[0]);
                exit(127);
            }
            int result = execv(resolved, commands[i].argv);
            dprintf(2, "shell: %s: %s\n", commands[i].argv[0], exec_failure_text(result));
            exit(result == OS_ERR_NOT_FOUND || result == OS_ERR_NOT_DIR ? 127 : 126);
        }
        if (previous_read >= 0)
            close(previous_read);
        if (next[1] >= 0)
            close(next[1]);
        previous_read = next[0];
        if (pid < 0) {
            dprintf(2, "osh: fork failed\n");
            result = 1;
            break;
        }
        pids[started++] = pid;
        setpgid(pid, pids[0]);
        if (i == 0 && !background && shell_interactive)
            tcsetpgrp(0, pids[0]);
    }
    if (previous_read >= 0)
        close(previous_read);
    if (background && started == count && !result) {
        shell_job_t *job = &jobs[job_slot];
        *job = (shell_job_t){.id = next_job_id++, .count = count};
        for (int i = 0; i < count; i++)
            job->pids[i] = pids[i];
        printf("[%d] %d\n", job->id, pids[count - 1]);
        return 0;
    }
    for (int i = 0; i < started; i++) {
        int status = 1;
        if (waitpid(pids[i], &status) < 0)
            result = 1;
        else if (i == started - 1 && !result)
            result = status;
    }
    if (!background && shell_interactive)
        tcsetpgrp(0, shell_pgid);
    return result;
}

static int expand_word(shell_line_t *line, const char *source, int last_status, char **result)
{
    if (!source) {
        *result = NULL;
        return 0;
    }
    size_t start = line->expanded_used;
    while (*source) {
        const char *value = NULL;
        char number[32];
        if (*source == SHELL_VAR_START) {
            const char *end = strchr(source + 1, SHELL_VAR_END);
            if (!end)
                return -1;
            if (end == source + 2 && source[1] == '?') {
                u_format(number, sizeof(number), "%d", last_status);
                value = number;
            } else {
                size_t length = (size_t)(end - source - 1);
                const char *ref = source + 1;
                if (!length)
                    return -1;
                unsigned index = 0;
                int positional = 1;
                for (size_t i = 0; i < length; i++) {
                    if (ref[i] < '0' || ref[i] > '9') {
                        positional = 0;
                        break;
                    }
                    if (index <= EXEC_MAX_ARGS)
                        index = index * 10 + (unsigned)(ref[i] - '0');
                }
                if (positional) {
                    value = index <= EXEC_MAX_ARGS ? shell_positionals[index] : NULL;
                } else {
                    char name[SHELL_INPUT_MAX + 1];
                    if (length >= sizeof(name))
                        return -1;
                    memcpy(name, ref, length);
                    name[length] = 0;
                    value = getenv(name);
                }
                if (!value)
                    value = "";
            }
            source = end + 1;
        } else {
            number[0] = *source++;
            number[1] = 0;
            value = number;
        }
        size_t length = strlen(value);
        if (length >= sizeof(line->expanded_storage) - line->expanded_used)
            return -1;
        memcpy(line->expanded_storage + line->expanded_used, value, length);
        line->expanded_used += length;
    }
    if (line->expanded_used >= sizeof(line->expanded_storage))
        return -1;
    line->expanded_storage[line->expanded_used++] = 0;
    *result = line->expanded_storage + start;
    return 0;
}

static int expand_command(shell_line_t *line, const shell_command_t *source,
                          shell_command_t *destination, int last_status)
{
    memset(destination, 0, sizeof(*destination));
    destination->argc = source->argc;
    destination->append = source->append;
    destination->separator = source->separator;
    for (int i = 0; i < source->argc; i++)
        if (expand_word(line, source->argv[i], last_status, &destination->argv[i]) != 0)
            return -1;
    if (expand_word(line, source->input, last_status, &destination->input) != 0 ||
        expand_word(line, source->output, last_status, &destination->output) != 0)
        return -1;
    return 0;
}

static int run_line(shell_line_t *line, int previous_status)
{
    int status = previous_status;
    int connector = SHELL_SEP_SEMI;
    for (int first = 0; first < line->count;) {
        int end = first;
        while (end + 1 < line->count && line->commands[end].separator == SHELL_SEP_PIPE)
            end++;
        int execute = connector == SHELL_SEP_SEMI || connector == SHELL_SEP_BACKGROUND ||
                      (connector == SHELL_SEP_AND && status == 0) ||
                      (connector == SHELL_SEP_OR && status != 0);
        if (execute) {
            line->expanded_used = 0;
            for (int i = first; i <= end; i++) {
                if (expand_command(line, &line->commands[i], &line->expanded_commands[i - first],
                                   status) != 0) {
                    printf("shell: expanded line too long\n");
                    status = 1;
                    execute = 0;
                    break;
                }
            }
            if (execute)
                status = run_pipeline(line->expanded_commands, end - first + 1,
                                      line->commands[end].separator == SHELL_SEP_BACKGROUND);
            if (status < 0)
                status = 1;
        }
        connector = line->commands[end].separator;
        first = end + 1;
    }
    return status;
}

static int osh_jobs(UNUSED char *argv[], int length)
{
    if (length) {
        dprintf(2, "usage: jobs\n");
        return 2;
    }
    reap_jobs();
    for (int i = 0; i < SHELL_MAX_JOBS; i++) {
        shell_job_t *job = &jobs[i];
        if (!job->id)
            continue;
        if (job_finished(job))
            printf("[%d] Done (%d) pid %d\n", job->id, job->last_status, job->pids[job->count - 1]);
        else
            printf("[%d] Running pid %d\n", job->id, job->pids[job->count - 1]);
    }
    return 0;
}

static int wait_job(shell_job_t *job)
{
    for (int i = 0; i < job->count; i++) {
        if (job->done[i])
            continue;
        int status = 1;
        int pid = waitpid(job->pids[i], &status);
        job->done[i] = 1;
        if (i == job->count - 1)
            job->last_status = pid < 0 ? 1 : status;
    }
    int result = job->last_status;
    job->id = 0;
    return result;
}

static int parse_job_id(const char *word)
{
    const char *number = word[0] == '%' ? word + 1 : word;
    int id = 0;
    if (!*number)
        return -1;
    for (; *number; number++) {
        if (*number < '0' || *number > '9' || id > 214748364 || (id == 214748364 && *number > '7'))
            return -1;
        id = id * 10 + *number - '0';
    }
    return id > 0 ? id : -1;
}

static int osh_wait(char *argv[], int length)
{
    if (length > 1) {
        dprintf(2, "usage: wait [job-id]\n");
        return 2;
    }
    reap_jobs();
    if (!length) {
        int result = 0;
        for (int i = 0; i < SHELL_MAX_JOBS; i++)
            if (jobs[i].id)
                result = wait_job(&jobs[i]);
        return result;
    }
    int id = parse_job_id(argv[0]);
    if (id < 0)
        return 2;
    for (int i = 0; i < SHELL_MAX_JOBS; i++)
        if (jobs[i].id == id)
            return wait_job(&jobs[i]);
    dprintf(2, "wait: no such job: %d\n", id);
    return 1;
}

static int osh_kill(char *argv[], int length)
{
    if (length != 1) {
        dprintf(2, "usage: kill job-id\n");
        return 2;
    }
    int id = parse_job_id(argv[0]);
    if (id < 0)
        return 2;
    reap_jobs();
    for (int i = 0; i < SHELL_MAX_JOBS; i++) {
        shell_job_t *job = &jobs[i];
        if (job->id != id)
            continue;
        if (job_finished(job)) {
            printf("kill: job %d already done\n", id);
            return 1;
        }
        if (kill(-job->pids[0], SIGTERM) < 0) {
            reap_jobs();
            printf("kill: job %d changed state; check jobs\n", id);
            return 1;
        }
        printf("kill: sent SIGTERM to job %d\n", id);
        return 0;
    }
    dprintf(2, "kill: no such job: %d\n", id);
    return 1;
}

static int osh_cd(char *argv[], int length)
{
    if (length == 1) {
        int ret = chdir(argv[0]);
        if (ret)
            dprintf(2, "cd: %s failed (%d)\n", argv[0], ret);
        return ret ? 1 : 0;
    } else {
        dprintf(2, "usage: cd path\n");
        return 2;
    }
}

static int osh_setname(char *argv[], int length)
{
    if (length == 0) {
        name[0] = '\0';
        return 0;
    } else if (length == 1) {
        int len = strlen(argv[0]);
        if (len > 63) {
            dprintf(2, "setname: name too long\n");
            return 2;
        } else {
            strcpy(&name[0], argv[0]);
            return 0;
        }
    } else {
        dprintf(2, "usage: setname [name]\n");
        return 2;
    }
}

static int osh_path(char *argv[], int length)
{
    if (length == 1 && strcmp(argv[0], "reload") == 0) {
        shell_path_t loaded;
        if (shell_path_load(&loaded) != 0) {
            dprintf(2, "path: cannot load %s; keeping current PATH\n", shell_path_config());
            return -1;
        }
        command_path = loaded;
        if (export_path() != 0)
            return -1;
    } else if (length != 0) {
        printf("path [reload]\n");
        return -1;
    }
    printf("PATH=");
    for (unsigned int i = 0; i < command_path.count; i++)
        printf("%s%s", i ? ":" : "", command_path.dirs[i]);
    printf("\n");
    return 0;
}

static int osh_exit(UNUSED char *argv[], int length)
{
    if (length == 0) {
        exit(0);
    } else {
        printf("exit\nexit this osh\n");
    }
    return -1;
}

static int osh_echo(char *argv[], int length)
{
    int first = length && strcmp(argv[0], "-n") == 0;
    for (int i = first; i < length; i++) {
        if (i > first && u_write_all(1, " ", 1) != 1)
            return 1;
        size_t size = strlen(argv[i]);
        if (u_write_all(1, argv[i], size) != (ssize_t)size)
            return 1;
    }
    if (!first && u_write_all(1, "\n", 1) != 1)
        return 1;
    return 0;
}

static int osh_pwd(UNUSED char *argv[], int length)
{
    if (length) {
        dprintf(2, "usage: pwd\n");
        return 2;
    }
    char *path = malloc(USER_PATH_MAX_BYTES);
    if (!path)
        return 1;
    int status = 1;
    if (getcwd(path, USER_PATH_MAX_BYTES) == 0) {
        size_t size = strlen(path);
        if (u_write_all(1, path, size) == (ssize_t)size && u_write_all(1, "\n", 1) == 1)
            status = 0;
    }
    free(path);
    return status;
}

static int osh_ll(char *argv[], int length)
{
    if (length > 1) {
        dprintf(2, "usage: ll [path]\n");
        return 2;
    }
    shell_command_t command = {0};
    command.argv[0] = "ls";
    command.argv[1] = "-l";
    command.argc = 2;
    if (length) {
        command.argv[2] = argv[0];
        command.argc++;
    }
    return run_pipeline(&command, 1, 0);
}
