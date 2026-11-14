#include "sysapi.h"
#include "exec_args.h"
#include "uconst.h"
#include "mem.h"
#include "uprintf.h"
#include "ustring.h"
#include "shell_path.h"
#include "uinput.h"

#define MAX_ARGS (EXEC_MAX_ARGS + 1)
#define MAX_INPUT_LENGTH 1024
// 命令行解析结果结构体
typedef struct command_line {
    char* command; // 命令名
    char* args[MAX_ARGS]; // 参数数组
    int argc; // 参数个数
} command_line_t;

typedef struct shell_function {
    char* name;
    int (*func)(char* argv[], int length);
} shell_function_t;

static int bash_cd(char* argv[], int length);
static int bash_setname(char* argv[], int length);
static int bash_exit(UNUSED char* argv[], int length);
static int bash_path(char* argv[], int length);

static shell_function_t functions[] = {
    { "cd", bash_cd },
    { "setname", bash_setname },
    { "exit", bash_exit },
    { "path", bash_path },
    { (void*)0, (void*)0 }
};

static int do_bash(struct command_line* cmd);
static int parse_command(const char* input, struct command_line* cmd);
static void free_command(struct command_line* cmd);
static const char* skip_whitespace(const char* str);

char* non_argv[] = { 0 };
char name[64];
static shell_path_t command_path;

int main(char* argv[])
{
    name[0] = 0;
    if (argv && argv[0] && argv[1]) {
        printf("usage: bash [script]\n");
        exit(1);
    }
    int script_fd = -1;
    int input_fd = 0;
    if (argv && argv[0]) {
        script_fd = open(argv[0], O_RDONLY, 0);
        if (script_fd < 0) {
            printf("bash: cannot open script: %s\n", argv[0]);
            exit(1);
        }
        input_fd = script_fd;
    }
    stat_t input_stat;
    if (fstat(input_fd, &input_stat) < 0) {
        printf("bash: cannot inspect input\n");
        exit(1);
    }
    int interactive = script_fd < 0 &&
                      (input_stat.mode & S_IFMT) == S_IFCHR;
    char* buffer = malloc(MAX_INPUT_LENGTH);
    char* path = interactive ? malloc(256) : NULL;
    if (!buffer || (interactive && !path)) {
        printf("shell: out of memory\n");
        exit(1);
    }
    shell_path_default(&command_path);
    if (shell_path_load(&command_path) != 0)
        printf("shell: settings unavailable; using PATH=%s\n",
               SHELL_PATH_DEFAULT);
    input_line_reader_t reader = {
        .fd = input_fd,
        /* A child command may read the same redirected fd 0. */
        .read_size = input_fd == 0 && !interactive ? 1 : 0,
    };
    struct command_line cmd;
    int last_status = 0;
    while (1) {
        if (interactive) {
            if (getcwd(path, 256) < 0)
                path[0] = '\0';
            printf("[root %s %s]$", &name[0], path);
        }
        int ret = input_line_next(&reader, buffer, MAX_INPUT_LENGTH);
        if (ret == INPUT_LINE_EOF)
            break;
        if (ret == INPUT_LINE_ERROR) {
            printf("bash: input read failed\n");
            last_status = 1;
            break;
        }
        if (ret == INPUT_LINE_INVALID) {
            printf("bash: input line too long or contains NUL\n");
            last_status = 1;
            continue;
        }
        if (ret == INPUT_LINE_TTY_OVERFLOW) {
            printf("bash: terminal input line too long\n");
            last_status = 1;
            continue;
        }
        const char *first = skip_whitespace(buffer);
        if (!*first || *first == '#')
            continue;
        ret = parse_command(buffer, &cmd);
        if (ret == -1) {
            printf("syntax error!\n");
            last_status = 1;
        } else {
            last_status = do_bash(&cmd);
        }
        free_command(&cmd);
    }
    if (script_fd >= 0)
        close(script_fd);
    free(path);
    free(buffer);
    exit(last_status);
}

static int do_bash(struct command_line* cmd)
{
    if (cmd->command == NULL)
        return -1;
    else {
        int i = 0;
        int builtin = 0;
        int ret = -1;
        while (functions[i].name) {
            if (strcmp(cmd->command, functions[i].name) == 0) {
                ret = functions[i].func(cmd->args, cmd->argc - 1);
                builtin = 1;
                goto end;
            }
            i++;
        }
        char resolved[USER_PATH_MAX_BYTES];
        int found = shell_path_resolve(&command_path, cmd->command,
                                       resolved, sizeof(resolved));
        if (found != 0) {
            printf(found == -2 ? "shell: command path too long: %s\n" :
                                 "shell: command not found: %s\n",
                   cmd->command);
            return -1;
        }
        int id = fork();
        if (id == 0) {
            exit(execv(resolved, (void *)cmd->args));
        } else if (id < 0) {
            printf("shell: fork failed\n");
            return -1;
        } else {
            waitpid(id, &ret);
        }
    end:
        if (!builtin) {
            if (ret != 0) {
                printf("err happened\n");
            }
        }
        return ret;
    }
}


static int bash_cd(char* argv[], int length)
{
    if (length == 1) {
        int ret = chdir(argv[0]);
        if (ret)
            printf("target failed!\n");
        return ret;
    } else {
        printf("cd [dest]\nto go to where you want!\n");
        return -1;
    }
}

static int bash_setname(char* argv[], int length)
{
    if (length == 0) {
        name[0] = '\0';
        return 0;
    } else if (length == 1) {
        int len = strlen(argv[0]);
        if (len > 63) {
            printf("name too long\n");
            return -1;
        } else {
            strcpy(&name[0], argv[0]);
            return 0;
        }
    } else {
        printf("setname [name]\njust enter a name for this tty\n");
        return -1;
    }
}

static int bash_path(char* argv[], int length)
{
    if (length == 1 && strcmp(argv[0], "reload") == 0) {
        shell_path_t loaded;
        if (shell_path_load(&loaded) != 0) {
            printf("path: cannot load %s; keeping current PATH\n",
                   SHELL_PATH_CONFIG);
            return -1;
        }
        command_path = loaded;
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

static int bash_exit(UNUSED char* argv[], int length)
{
    if (length == 0) {
        exit(0);
    } else {
        printf("exit\nexit this bash\n");
    }
    return -1;
}

// 判断字符是否为空白字符
static int is_whitespace(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

// 跳过空白字符
static const char* skip_whitespace(const char* str)
{
    while (*str && is_whitespace(*str)) {
        str++;
    }
    return str;
}

// 解析引号内的字符串
static const char* parse_quoted_string(const char* str, char** result)
{
    char quote = *str;
    const char* start = str + 1;
    const char* end = start;

    // 找到匹配的引号
    while (*end && *end != quote) {
        if (*end == '\\' && *(end + 1) == quote) {
            // 处理转义字符
            end += 2;
        } else {
            end++;
        }
    }

    if (*end != quote) {
        // 引号不匹配
        return NULL;
    }

    // 分配内存并复制字符串
    size_t len = end - start;
    *result = malloc(len + 1);
    if (!*result) {
        return NULL;
    }

    // 复制并处理转义字符
    char* dest = *result;
    const char* src = start;
    while (src < end) {
        if (*src == '\\' && *(src + 1) == quote) {
            *dest++ = quote;
            src += 2;
        } else {
            *dest++ = *src++;
        }
    }
    *dest = '\0';

    return end + 1; // 返回引号后的位置
}

static int parse_command(const char* input, struct command_line* cmd)
{
    if (!input || !cmd) {
        return -1;
    }

    // 初始化结构体
    memset(cmd, 0, sizeof(struct command_line));
    cmd->argc = 0;

    const char* p = skip_whitespace(input);
    int arg_index = 0;

    while (*p && arg_index < MAX_ARGS - 1) {
        if (*p == '"' || *p == '\'') {
            // 处理引号字符串
            char* arg = NULL;
            p = parse_quoted_string(p, &arg);
            if (!p) {
                free_command(cmd);
                return -1;
            }

            if (arg_index == 0) {
                cmd->command = arg;
            } else {
                cmd->args[arg_index - 1] = arg;
            }
            cmd->argc++;
            arg_index++;

        } else {
            if (*p == '>' || *p == '<' || *p == '&') {
                free_command(cmd);
                return -1;
            }
            // 处理普通参数
            const char* start = p;
            while (*p && !is_whitespace(*p) && *p != '>' && *p != '<' && *p != '&') {
                p++;
            }

            size_t len = p - start;
            if (len > 0) {
                char* arg = malloc(len + 1);
                if (!arg) {
                    free_command(cmd);
                    return -1;
                }

                memcpy(arg, (void *)start, len);
                arg[len] = '\0';

                if (arg_index == 0) {
                    cmd->command = arg;
                } else {
                    cmd->args[arg_index - 1] = arg;
                }
                cmd->argc++;
                arg_index++;
            }
        }

        p = skip_whitespace(p);
    }

    // 设置参数列表的结束标记
    if (arg_index > 0 && arg_index < MAX_ARGS) {
        cmd->args[arg_index - 1] = NULL;
    }

    return 0;
}

static void free_command(struct command_line* cmd)
{
    if (!cmd)
        return;

    if (cmd->command) {
        free(cmd->command);
        cmd->command = NULL;
    }

    for (int i = 0; i < cmd->argc - 1 && i < MAX_ARGS - 1; i++) {
        if (cmd->args[i]) {
            free(cmd->args[i]);
            cmd->args[i] = NULL;
        }
    }

    cmd->argc = 0;
}
