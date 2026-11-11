#include "const.h"
#include <stdint.h>
#include "fs/fs.h"
#include "mm/mm.h"
#include "task.h"

uint64_t sys_time(void);
int sys_open(const char *path, int flags, int mode);
ssize_t sys_read(int fd, char *buf, size_t count);
ssize_t sys_write(int fd, const char *buf, size_t count);
int sys_close(int fd);
off_t sys_lseek(int fd, off_t offset, int whence);
int sys_mkdir(const char *path, int mode);
int sys_rmdir(const char *path);
int sys_unlink(const char *path);
int sys_chdir(const char *path);
int sys_ftruncate(int fd, off_t length);
int sys_truncate(const char *path, off_t length);
int sys_rename(const char *oldpath, const char *newpath);
int sys_dup(int oldfd);
int sys_dup2(int oldfd, int newfd);
int sys_getcwd(char *buf, size_t size);
int sys_mount(const char *dev_path,const char *to_path);
int sys_umount(const char *target_path);
int sys_reload_partition(char *target);
int sys_getdent(int fd, struct dirent __user *dirp, unsigned int count);
_Noreturn void sys_exit(int exit_status);
void sys_yield(void);
int sys_waitpid(int pid, int *status);
int sys_sync(void);
int sys_execv(const char* path, char* const argv[]);
int sys_reboot(int cmd);
int sys_clock_gettime(void *addr);
int sys_pipe(int pipe[2]);
int sys_fstat(int fd, stat_t *stat);
int sys_uuid_config(char *path, char uuid[37], bool read);

#define USER_PATH_MAX_BYTES 4096
#define USER_EXEC_MAX_ARGS 31

/* Only the syscall table uses these wrappers; kernel callers keep their buffers. */
static bool user_path_ok(const char *path)
{
    return user_cstring_accessible(get_current()->cr3, path,
                                   USER_PATH_MAX_BYTES);
}

static int user_open(const char *path, int flags, int mode)
{
    return user_path_ok(path) ? sys_open(path, flags, mode) : -1;
}

static int user_mkdir(const char *path, int mode)
{
    return user_path_ok(path) ? sys_mkdir(path, mode) : -1;
}

static int user_rmdir(const char *path)
{
    return user_path_ok(path) ? sys_rmdir(path) : -1;
}

static int user_unlink(const char *path)
{
    return user_path_ok(path) ? sys_unlink(path) : -1;
}

static int user_chdir(const char *path)
{
    return user_path_ok(path) ? sys_chdir(path) : -1;
}

static int user_umount(const char *path)
{
    return user_path_ok(path) ? sys_umount(path) : -1;
}

static int user_truncate(const char *path, off_t length)
{
    return user_path_ok(path) ? sys_truncate(path, length) : -1;
}

static int user_rename(const char *oldpath, const char *newpath)
{
    return user_path_ok(oldpath) && user_path_ok(newpath) ?
           sys_rename(oldpath, newpath) : -1;
}

static int user_mount(const char *dev_path, const char *to_path)
{
    return user_path_ok(dev_path) && user_path_ok(to_path) ?
           sys_mount(dev_path, to_path) : -1;
}

static int user_reload_partition(char *target)
{
    return user_path_ok(target) ? sys_reload_partition(target) : -1;
}

static int user_uuid_config(char *path, char uuid[37], bool read)
{
    return user_path_ok(path) ? sys_uuid_config(path, uuid, read) : -1;
}

static int user_execv(const char *path, char *const argv[])
{
    if (!user_path_ok(path))
        return -1;
    uint64_t cr3 = get_current()->cr3;
    uintptr_t base = (uintptr_t)argv;
    for (size_t i = 0; i <= USER_EXEC_MAX_ARGS; i++) {
        size_t offset = i * sizeof(char *);
        if (base > UINTPTR_MAX - offset)
            return -5;
        char *const *slot = (char *const *)(base + offset);
        if (!user_buffer_accessible(cr3, slot, sizeof(*slot), false))
            return -5;
        char *arg = *slot;
        if (!arg)
            return sys_execv(path, argv);
        if (i == USER_EXEC_MAX_ARGS ||
            !user_cstring_accessible(cr3, arg, 3072))
            return -5;
    }
    return -5;
}

void *syscall_table[MAX_SYSCALL_NUM] = {
    sys_time,
    user_open,
    sys_read,
    sys_write,
    sys_close,
    sys_lseek,
    user_mkdir,
    user_rmdir,
    user_unlink,
    user_chdir,
    sys_ftruncate,
    user_truncate,
    user_rename,
    sys_dup,
    sys_dup2,
    sys_getcwd,
    user_mount,
    user_umount,
    user_reload_partition,
    sys_getdent,
    sys_exit,
    sys_yield,
    sys_waitpid,
    sys_sync,
    NULL, /* fork */
    user_execv,
    sys_reboot,
    sys_clock_gettime,
    sys_pipe,
    sys_fstat,
    user_uuid_config,
};
