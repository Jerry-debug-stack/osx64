#include "sysapi.h"
#include "exec_args.h"
#include "uconst.h"
#include "mem.h"
#include "uprintf.h"
#include "ustring.h"
#include "shell_path.h"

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
static int bash_mount(char* argv[], int length);
static int bash_umount(char* argv[], int length);
static int bash_setname(char* argv[], int length);
static int bash_reboot(UNUSED char* argv[], int length);
static int bash_poweroff(UNUSED char* argv[], int length);
static int bash_exit(UNUSED char* argv[], int length);
static int bash_sync(UNUSED char* argv[], int length);
static int bash_uuid_read(char* argv[], int length);
static int bash_uuid_write(char* argv[], int length);
static int bash_truncate(char* argv[], int length);
static int bash_scan(UNUSED char* argv[], int length);
static int bash_unplug(char* argv[], int length);
static int bash_path(char* argv[], int length);

static shell_function_t functions[] = {
    { "cd", bash_cd },
    { "mount", bash_mount },
    { "umount", bash_umount },
    { "setname", bash_setname },
    { "reboot", bash_reboot },
    { "poweroff", bash_poweroff },
    { "exit", bash_exit },
    { "sync", bash_sync },
    { "truncate", bash_truncate },
    { "uuid_read", bash_uuid_read },
    { "uuid_write", bash_uuid_write },
    { "scan", bash_scan },
    { "unplug", bash_unplug },
    { "path", bash_path },
    { (void*)0, (void*)0 }
};

static int do_bash(struct command_line* cmd);
static int parse_command(const char* input, struct command_line* cmd);
static void free_command(struct command_line* cmd);

char* non_argv[] = { 0 };
char name[64];
static shell_path_t command_path;

int main(UNUSED char* argv[])
{
    name[0] = 0;
    char* buffer = malloc(1024);
    char* path = malloc(256);
    if (!buffer || !path) {
        printf("shell: out of memory\n");
        exit(1);
    }
    shell_path_default(&command_path);
    if (shell_path_load(&command_path) != 0)
        printf("shell: settings unavailable; using PATH=%s\n",
               SHELL_PATH_DEFAULT);
    buffer[1023] = 0;
    struct command_line cmd;
    int ret;
    while (1) {
        getcwd(path, 256);
        printf("[root %s %s]$", &name[0], path);
        ret = read(0,buffer,1023);
        while (ret < 0)
        {
            ret = read(0,buffer,1023);
        }
        buffer[ret] = '\0';
        ret = parse_command(buffer, &cmd);
        if (ret == -1)
            printf("syntax error!\n");
        else {
            ret = do_bash(&cmd);
            if (ret != 0)
                __asm__ __volatile__("nop" :::);
        }
        free_command(&cmd);
    }
    exit(0);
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

static int bash_mount(char* argv[], int length)
{
    if (length == 2) {
        int ret = mount(argv[0], argv[1]);
        if (ret)
            printf("target failed!\n");
        return ret;
    } else {
        printf("mount [target] [mount_point]\nto mount the want things\n");
        return -1;
    }
}

static int bash_umount(char* argv[], int length)
{
    if (length == 1) {
        int ret = umount(argv[0]);
        if (ret)
            printf("target failed!\n");
        return ret;
    } else {
        printf("umount [target]\nto umount the things\n");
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

static int bash_reboot(UNUSED char* argv[], int length)
{
    if (length == 0)
        reboot(REBOOT_CMD_RESTART);
    else
        printf("reboot\nto restart your computer\n");
    return -1;
}

static int bash_poweroff(UNUSED char* argv[], int length)
{
    if (length == 0)
        reboot(REBOOT_CMD_POWER_OFF);
    else
        printf("poweroff\nto power off your computer\n");
    return -1;
}

static int bash_sync(UNUSED char* argv[], int length){
    if (length == 0){
        int ret = sync();
        if (ret < 0)
            printf("sync: writeback failed\n");
        return ret;
    }else{
        printf("sync\nwrite back filesystems and flush device caches\n");
        return -1;
    }
}

static int bash_scan(UNUSED char* argv[], int length)
{
    if (length != 0) {
        printf("scan\nscan connected USB ports\n");
        return -1;
    }
    int result = usb_scan();
    printf(result == 0 ? "USB scan complete\n" : "USB scan timed out\n");
    return result;
}

static int bash_unplug(char* argv[], int length)
{
    if (length != 1) {
        printf("unplug /dev/sdX\nsafely detach an unmounted USB disk\n");
        return -1;
    }
    int result = usb_unplug(argv[0]);
    printf(result == 0 ? "USB disk safe to remove\n" :
                         "USB disk busy or detach failed\n");
    return result;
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

static int bash_uuid_read(char* argv[], int length){
    if (length != 1){
        printf("uuid_read [path]\nto read the uuid\n");
        return -1;
    } else {
        char temp[37];
        int ret = uuid_config(argv[0],temp,true);
        if (!ret){
            printf("read %s,UUID:%s\n",argv[0],temp);
        } else {
            printf("UUID read failed");
        }
        return ret;
    }
}

static int bash_uuid_write(char* argv[], int length){
    if (length != 2){
        printf("uuid_config [path] [new_uuid]\nto set the uuid\n");
        return -1;
    } else {
        int ret = uuid_config(argv[0],argv[1],false);
        if (!ret){
            printf("successfully set %s,UUID:%s\n",argv[0],argv[1]);
        }else{
            printf("set failed\n");
        }
        return ret;
    }
}

static int bash_truncate(char* argv[], int length){
    if (length != 2){
        printf("truncate [path] [length]\n to truncate a file\n");
        return -1;
    } else {
        uint64_t length;
        if (sscanf((void *)argv[1], "%ld", &length) != 1){
            printf("length not valid\n");
            return -1;
        }
        if (truncate(argv[0], length)){
            printf("truncate failed\n");
            return -1;
        } else {
            return 0;
        }
    }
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
