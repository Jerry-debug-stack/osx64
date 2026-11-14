#include "sysapi.h"
#include "exec_args.h"
#include "uconst.h"
#include "mem.h"
#include "uprintf.h"
#include "ustring.h"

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
static int bash_ls(UNUSED char* argv[], int length);
static int bash_setname(char* argv[], int length);
static int bash_clear(UNUSED char* argv[], int length);
static int bash_mkdir(char* argv[], int length);
static int bash_rmdir(char* argv[], int length);
static int bash_touch(char* argv[], int length);
static int bash_cat(char* argv[], int length);
static int bash_rm(char* argv[], int length);
static int bash_mv(char* argv[], int length);
static int bash_cp(char* argv[], int length);
static int bash_reboot(UNUSED char* argv[], int length);
static int bash_poweroff(UNUSED char* argv[], int length);
static int bash_whoami(UNUSED char* argv[], int length);
static int bash_exit(UNUSED char* argv[], int length);
static int bash_sync(UNUSED char* argv[], int length);
static int bash_uuid_read(char* argv[], int length);
static int bash_uuid_write(char* argv[], int length);
static int bash_truncate(char* argv[], int length);
static int bash_file_info(char* argv[], int length);
static int bash_scan(UNUSED char* argv[], int length);
static int bash_unplug(char* argv[], int length);

static shell_function_t functions[] = {
    { "cd", bash_cd },
    { "mount", bash_mount },
    { "umount", bash_umount },
    { "ls", bash_ls },
    { "setname", bash_setname },
    { "clear", bash_clear },
    { "mkdir", bash_mkdir },
    { "rmdir", bash_rmdir },
    { "touch", bash_touch },
    { "cat", bash_cat },
    { "rm", bash_rm },
    { "mv", bash_mv },
    { "cp", bash_cp },
    { "reboot", bash_reboot },
    { "poweroff", bash_poweroff },
    { "whoami", bash_whoami },
    { "exit", bash_exit },
    { "sync", bash_sync },
    { "truncate", bash_truncate },
    { "uuid_read", bash_uuid_read },
    { "uuid_write", bash_uuid_write },
    { "file_info", bash_file_info },
    { "scan", bash_scan },
    { "unplug", bash_unplug },
    { (void*)0, (void*)0 }
};

static int do_bash(struct command_line* cmd);
static int parse_command(const char* input, struct command_line* cmd);
static void free_command(struct command_line* cmd);

char* non_argv[] = { 0 };
char name[64];

int main(UNUSED char* argv[])
{
    name[0] = 0;
    char* buffer = malloc(1024);
    char* path = malloc(256);
    if (!buffer || !path) {
        printf("shell: out of memory\n");
        exit(1);
    }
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
        int id = fork();
        if (id == 0) {
            exit(execv((void *)cmd->command, (void *)cmd->args));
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

static int bash_ls(UNUSED char* argv[], int length)
{
    if (length == 0) {
        char path[256];
        getcwd(&path[0], 256);
        int fd = open(&path[0], O_RDONLY | O_DIRECTORY,0);
        if (fd < 0) {
            printf("not able to open work folder\n");
            return -1;
        }
        dirent_t *dir = malloc(4096); 
        if (!dir) {
            close(fd);
            return -1;
        }

        while (1) {
            int ret = getdent(fd,dir,4096);
            if (ret == 0){
                if (dir->d_type == DT_DIR)
                    printf("%s/ ", dir->d_name);
                else
                    printf("%s ", dir->d_name);
            }else{
                break;
            }
        }
        printf("\n");
        free(dir);
        close(fd);
        return 0;
    } else {
        printf("ls\nto show what's in the dir\n");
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

static int bash_clear(UNUSED char* argv[], int length)
{
    if (length == 0) {
        printf("\f");
        return 0;
    } else {
        printf("clear\nclear the screen\n");
        return -1;
    }
}

static int bash_mkdir(char* argv[], int length)
{
    if (length == 1) {
        int ret = mkdir(argv[0],0755);
        if (ret)
            printf("mkdir failed\n");
        return ret;
    } else {
        printf("mkdir [target]\nmake a dir\n");
        return -1;
    }
}

static int bash_rmdir(char* argv[], int length)
{
    if (length == 1) {
        int ret = rmdir(argv[0]);
        if (ret)
            printf("rmdir failed\n");
        return ret;
    } else {
        printf("rmdir [target]\nremove a dir\n");
        return -1;
    }
}

static int bash_touch(char* argv[], int length)
{
    if (length == 1) {
        int fd = open(argv[0], O_CREAT,0755);
        if (fd < 0) {
            printf("Create failed and doesn't exist\n");
            return -1;
        } else {
            close(fd);
            return 0;
        }
    } else {
        printf("touch [name]\ncreate a file\n");
        return -1;
    }
}

static int bash_cat(char* argv[], int length)
{
    if (length == 1) {
        int fd = open(argv[0], O_RDONLY, 0);
        if (fd < 0) {
            printf("Open failed\n");
            return -1;
        } else {
            char buffer[129];
            int size = read(fd, &buffer[0], 128);
            if (size < 0) {
                printf("read failed\n");
            } else if (size > 0) {
                buffer[size] = '\0';
                printf("content:\n%s\n", &buffer[0]);
            } else {
                printf("\n");
            }
            close(fd);
            return 0;
        }
    } else {
        printf("cat [name]\nshow file info\n");
        return -1;
    }
}

static int bash_rm(char* argv[], int length)
{
    if (length == 1) {
        int ret = unlink(argv[0]);
        if (ret)
            printf("Delete failed!\n");
        return ret;
    } else {
        printf("rm [name]\nremove file only!!\n");
        return -1;
    }
}

static int bash_mv(char* argv[], int length)
{
    if (length == 2) {
        int ret = rename(argv[0], argv[1]);
        if (ret)
            printf("mv failed!\n");
        return ret;
    } else {
        printf("mv [target] [destination]\nmove file\n");
        return -1;
    }
}

static int copy_file(const char *src, const char *dst) {
    int src_fd = open(src, O_RDONLY, 0);
    if (src_fd < 0) {
        printf("cp: cannot open '%s'\n", src);
        return -1;
    }

    int dst_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (dst_fd < 0) {
        close(src_fd);
        printf("cp: cannot create '%s'\n", dst);
        return -1;
    }

    char buf[4096];
    ssize_t bytes_read, bytes_written;

    while (1) {
        bytes_read = read(src_fd, buf, sizeof(buf));
        if (bytes_read < 0) {
            printf("cp: read error\n");
            close(src_fd);
            close(dst_fd);
            return -1;
        }
        if (bytes_read == 0)
            break;

        char *p = buf;
        ssize_t remaining = bytes_read;
        while (remaining > 0) {
            bytes_written = write(dst_fd, p, remaining);
            if (bytes_written <= 0) {
                printf("cp: write error\n");
                close(src_fd);
                close(dst_fd);
                return -1;
            }
            remaining -= bytes_written;
            p += bytes_written;
        }
    }

    close(src_fd);
    close(dst_fd);
    printf("cp: copied '%s' to '%s'\n", src, dst);
    return 0;
}

// 递归复制目录或文件
static int cp_entry(const char *src, const char *dst) {
    stat_t st;
    int fd;

    // 打开源路径以获取类型
    fd = open(src, O_RDONLY, 0);
    if (fd < 0) {
        printf("cp: cannot open '%s'\n", src);
        return -1;
    }
    if (fstat(fd, &st) < 0) {
        close(fd);
        printf("cp: cannot stat '%s'\n", src);
        return -1;
    }

    // 判断源是文件还是目录
    if (S_ISREG(st.mode)) {
        // 源是普通文件
        close(fd);

        // 检查目标是否存在，以及是否为目录
        int dst_fd = open(dst, O_RDONLY, 0);
        if (dst_fd >= 0) {
            struct stat dst_st;
            if (fstat(dst_fd, &dst_st) == 0 && S_ISDIR(dst_st.mode)) {
                // 目标是目录：将文件复制到目录下，保留原名
                close(dst_fd);
                char new_dst[256];
                const char *base = strrchr(src, '/');
                base = base ? base + 1 : src;
                sprintf(new_dst, "%s/%s", sizeof(new_dst), dst, base);
                return copy_file(src, new_dst);
            }
            close(dst_fd);
        }
        // 其他情况：直接复制到目标路径（覆盖或新建）
        return copy_file(src, dst);
    }
    else if (S_ISDIR(st.mode)) {
        // 源是目录
        close(fd);

        int tmpfd = open(dst, O_RDONLY, 0);
        // 要求目标路径必须不存在（不能覆盖已有目录）
        if (tmpfd >= 0) {
            printf("cp: target '%s' already exists (cannot overwrite directory)\n", dst);
            close(tmpfd);
            return -1;
        }

        // 创建目标目录（权限 0755）
        if (mkdir(dst, 0755) < 0) {
            printf("cp: cannot create directory '%s'\n", dst);
            return -1;
        }

        // 打开源目录准备遍历
        int dir_fd = open(src, O_RDONLY, 0);
        if (dir_fd < 0) {
            printf("cp: cannot open directory '%s'\n", src);
            return -1;
        }

        // 分配缓冲区存储目录项
        char buf[4096];
        struct dirent *dir = (struct dirent *)buf;

        while (1) {
            int ret = getdent(dir_fd, dir, sizeof(buf));
            if (ret != 0)  // getdent 返回 0 表示成功读到一个条目，非0表示结束或出错
                break;

            // 跳过 "." 和 ".."
            if (strcmp(dir->d_name, ".") == 0 || strcmp(dir->d_name, "..") == 0)
                continue;

            // 构建源和目标子路径
            char sub_src[256], sub_dst[256];
            sprintf(sub_src, "%s/%s", sizeof(sub_src), src, dir->d_name);
            sprintf(sub_dst, "%s/%s", sizeof(sub_dst), dst, dir->d_name);

            // 递归复制子项
            if (cp_entry(sub_src, sub_dst) < 0) {
                close(dir_fd);
                return -1;
            }
        }

        close(dir_fd);
        printf("cp: copied directory '%s' to '%s'\n", src, dst);
        return 0;
    }
    else {
        // 其他文件类型（如设备、管道等）暂不支持
        close(fd);
        printf("cp: '%s' is not a regular file or directory\n", src);
        return -1;
    }
}

static int bash_cp(char* argv[], int length)
{
    if (length != 2) {
        printf("cp [source] [destination]\nCopy file or directory recursively.\n");
        return -1;
    }

    const char *src = argv[0];
    const char *dst = argv[1];

    return cp_entry(src, dst);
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

static int bash_whoami(UNUSED char* argv[], int length)
{
    if (length == 0) {
        printf("root\n");
        return 0;
    } else {
        printf("whoami\nreturn your username\n");
        return -1;
    }
}

static int bash_sync(UNUSED char* argv[], int length){
    if (length == 0){
        int ret = sync();
        if (ret < 0)
            printf("sync: writeback failed\n");
        return ret;
    }else{
        printf("sync\nwrite back all superblocks and group descriptors\n");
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

static int bash_file_info(char* argv[], int length){
    if (length != 1){
        printf("file_info [path]\nshow status about a file\n");
        return -1;
    } else {
        stat_t stat;
        int fd = open(argv[0], O_RDONLY, 0);
        if (fd < 0){
            printf("file not found:%s\n",argv[0]);
            return -1;
        }
        if (fstat(fd,&stat) != 0){
            printf("file fstat error:%s\n",argv[0]);
            close(fd);
            return -1;
        }
        printf("file :%s\nsize:%ld\nread write unit:%ldbyte(s)\n",argv[0],stat.file_size * stat.block_size,stat.block_size);
        switch (stat.mode)
        {
        case DT_BLK:
            printf("type:block device\n");
            break;
        case DT_CHR:
            printf("type:character device\n");
            break;
        case DT_FIFO:
            printf("type:pipe or fifo\n");
            break;
        case DT_LNK:
            printf("type:link\n");
            break;
        case DT_REG:
            printf("regular file\n");
            break;
        case DT_SOCK:
            printf("socket file\n");
            break;
        case DT_DIR:
            printf("directory\n");
            break;
        default:
            printf("type:unknown\n");
            break;
        }
        close(fd);
        return 0;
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
