#ifndef OS_USER_CONST_H
#define OS_USER_CONST_H

#include "uerror.h"

/* Kernel and userland use these syscall argument limits. */
#define USER_IO_MAX_BYTES   (64UL * 1024 * 1024)
#define USER_PATH_MAX_BYTES 4096

/* A canonical PTY read reports a discarded overlong input line. */
#define TTY_READ_LINE_TOO_LONG (-2)
/* A blocking user call returned because an unmasked signal is pending. */
#define USER_ERR_INTERRUPTED (-4)

/* execv/execve fail with one of these values. A successful exec does not
 * return. These codes belong to exec; other syscalls can assign different
 * meanings to the same negative numbers. */
#define EXEC_ERR_INVALID   (-1) /* missing path or argument vector */
#define EXEC_ERR_NO_MEMORY (-2)
#define EXEC_ERR_FORMAT    (-3) /* file is not an executable ELF image */
#define EXEC_ERR_PATH      (-4) /* path too long, changed, or cannot open */
#define EXEC_ERR_ARGS      (-5) /* inaccessible or oversized argv/envp */

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

#define O_ACCMODE 00000003
#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR 2

#define O_CREAT 00000100 /* 创建文件 */
#define O_EXCL 00000200 /* 独占创建 */
#define O_NOCTTY 00000400 /* 不分配控制终端 */
#define O_TRUNC 00001000 /* 截断文件 */
#define O_APPEND 00002000 /* 追加模式 */
#define O_NONBLOCK 00004000 /* 非阻塞模式 */
#define O_SYNC 00010000 /* 同步写入 */
#define O_ASYNC 00020000 /* 异步I/O */
#define O_LARGEFILE 00100000 /* 大文件支持 */
#define O_DIRECTORY 00200000 /* 必须是目录 */
#define O_NOFOLLOW 00400000 /* 不跟随符号链接 */
#define O_CLOEXEC 02000000 /* 执行时关闭 */

#define DT_UNKNOWN  0
#define DT_REG      1   // 普通文件
#define DT_DIR      2   // 目录
#define DT_CHR      3   // 字符设备
#define DT_BLK      4   // 块设备
#define DT_FIFO     5   // FIFO
#define DT_SOCK     6   // 套接字
#define DT_LNK      7   // 符号链接

/* 文件类型（已在之前定义） */
#define S_IFMT   0170000
#define S_IFDIR  0040000
#define S_IFREG  0100000
#define S_IFLNK  0120000
#define S_IFSOCK 0140000
#define S_IFBLK  0060000
#define S_IFCHR  0020000
#define S_IFIFO  0010000

/* 权限位 */
#define S_IRWXU  00700   /* 所有者读、写、执行 */
#define S_IRUSR  00400   /* 所有者读 */
#define S_IWUSR  00200   /* 所有者写 */
#define S_IXUSR  00100   /* 所有者执行 */

#define S_IRWXG  00070   /* 组读、写、执行 */
#define S_IRGRP  00040   /* 组读 */
#define S_IWGRP  00020   /* 组写 */
#define S_IXGRP  00010   /* 组执行 */

#define S_IRWXO  00007   /* 其他人读、写、执行 */
#define S_IROTH  00004   /* 其他人读 */
#define S_IWOTH  00002   /* 其他人写 */
#define S_IXOTH  00001   /* 其他人执行 */

#define S_ISDIR(mode)  (((mode) & S_IFMT) == S_IFDIR)
#define S_ISREG(mode)  (((mode) & S_IFMT) == S_IFREG)

#define REBOOT_CMD_POWER_OFF 0
#define REBOOT_CMD_RESTART 1
#define REBOOT_CMD_FORCE_RESTART 2
#define REBOOT_CMD_FORCE_POWER_OFF 3

#ifdef __GNUC__
#define UNUSED __attribute__((unused))
#else
#define UNUSED
#endif

#endif
