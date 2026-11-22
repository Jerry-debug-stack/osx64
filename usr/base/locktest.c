#include "sysapi.h"
#include "uconst.h"
#include "uerror.h"
#include "uprintf.h"
#include "ustring.h"
#include "mem.h"

/* Native-side struct flock layout must match the kernel/newlib ABI. */
struct flock_native {
    short l_type;
    short l_whence;
    long l_start;
    long l_len;
    short l_pid;
    short l_xxx;
};

#define F_GETLK_N 7
#define F_SETLK_N 8
#define F_SETLKW_N 9
#define F_RDLCK_N 1
#define F_WRLCK_N 2
#define F_UNLCK_N 3
#define LOCK_SH_N 1
#define LOCK_EX_N 2
#define LOCK_NB_N 4
#define LOCK_UN_N 8

extern int __os_sys_flock(int fd, int operation);
extern int __os_sys_fcntl(int fd, int command, void *argument);
extern int __os_sys_getppid(void);

static const char *path = "/root/locktest.dat";

static int write_file(void)
{
    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (fd < 0) return -1;
    char block[1024];
    memset(block, 0x5a, sizeof(block));
    int ok = write(fd, block, sizeof(block)) == (ssize_t)sizeof(block);
    close(fd);
    return ok ? 0 : -1;
}

static int wait_exit(int pid)
{
    int status = 0;
    if (waitpid(pid, &status) != pid)
        return -1;
    return status;
}

static int test_flock(void)
{
    int fd = open(path, O_RDWR, 0);
    if (fd < 0 || __os_sys_flock(fd, LOCK_EX_N) != 0) {
        if (fd >= 0) close(fd);
        return -1;
    }
    int pid = fork();
    if (pid == 0) {
        int child = open(path, O_RDWR, 0);
        int result = child < 0 ? -2 :
                     __os_sys_flock(child, LOCK_EX_N | LOCK_NB_N);
        if (child >= 0) close(child);
        printf("flock_child_ex_conflict=%d\n", result);
        exit(result == OS_ERR_AGAIN ? 0 : 1);
    }
    if (pid < 0 || wait_exit(pid) != 0) {
        __os_sys_flock(fd, LOCK_UN_N);
        close(fd);
        return -1;
    }
    if (__os_sys_flock(fd, LOCK_UN_N) != 0) {
        close(fd);
        return -1;
    }
    close(fd);
    printf("flock EX/NB conflict: PASS\n");
    return 0;
}

static int test_record_disjoint(void)
{
    int fd = open(path, O_RDWR, 0);
    if (fd < 0) return -1;
    struct flock_native lock;
    memset(&lock, 0, sizeof(lock));
    lock.l_type = F_WRLCK_N;
    lock.l_whence = SEEK_SET;
    lock.l_start = 0;
    lock.l_len = 1024;
    if (__os_sys_fcntl(fd, F_SETLK_N, &lock) != 0) {
        close(fd);
        return -1;
    }
    int pid = fork();
    if (pid == 0) {
        int child = open(path, O_RDWR, 0);
        struct flock_native disjoint = lock;
        disjoint.l_start = 1024;
        int first = child < 0 ? -2 :
                    __os_sys_fcntl(child, F_SETLK_N, &disjoint);
        struct flock_native overlap = lock;
        overlap.l_len = 2048;
        int second = child < 0 ? -2 :
                     __os_sys_fcntl(child, F_SETLK_N, &overlap);
        if (child >= 0) close(child);
        printf("record_disjoint=%d record_overlap=%d\n", first, second);
        exit(first == 0 && second == OS_ERR_AGAIN ? 0 : 1);
    }
    if (pid < 0 || wait_exit(pid) != 0) {
        close(fd);
        return -1;
    }
    close(fd);
    printf("record disjoint/overlap: PASS\n");
    return 0;
}

static int test_record_close_release(void)
{
    int first = open(path, O_RDWR, 0);
    int second = open(path, O_RDWR, 0);
    if (first < 0 || second < 0) {
        if (first >= 0) close(first);
        if (second >= 0) close(second);
        return -1;
    }
    struct flock_native lock;
    memset(&lock, 0, sizeof(lock));
    lock.l_type = F_WRLCK_N;
    lock.l_whence = SEEK_SET;
    lock.l_start = 0;
    lock.l_len = 1024;
    if (__os_sys_fcntl(first, F_SETLK_N, &lock) != 0) {
        close(first);
        close(second);
        return -1;
    }
    /* Any close by this process releases all record locks on the inode. */
    close(second);
    int pid = fork();
    if (pid == 0) {
        int child = open(path, O_RDWR, 0);
        int result = child < 0 ? -2 :
                     __os_sys_fcntl(child, F_SETLK_N, &lock);
        if (child >= 0) close(child);
        printf("record_after_other_close=%d\n", result);
        exit(result == 0 ? 0 : 1);
    }
    if (pid < 0 || wait_exit(pid) != 0) {
        close(first);
        return -1;
    }
    close(first);
    printf("record close-release: PASS\n");
    return 0;
}


static int test_flock_shared(void)
{
    int fd = open(path, O_RDWR, 0);
    if (fd < 0 || __os_sys_flock(fd, LOCK_SH_N) != 0) {
        if (fd >= 0) close(fd);
        return -1;
    }
    int pid = fork();
    if (pid == 0) {
        int child = open(path, O_RDWR, 0);
        int result = child < 0 ? -2 :
                     __os_sys_flock(child, LOCK_SH_N | LOCK_NB_N);
        if (child >= 0) close(child);
        printf("flock_child_sh=%d\n", result);
        exit(result == 0 ? 0 : 1);
    }
    if (pid < 0 || wait_exit(pid) != 0) {
        __os_sys_flock(fd, LOCK_UN_N);
        close(fd);
        return -1;
    }
    __os_sys_flock(fd, LOCK_UN_N);
    close(fd);
    printf("flock SH/SH: PASS\n");
    return 0;
}

static int test_flock_dup_final_close(void)
{
    int fd = open(path, O_RDWR, 0);
    if (fd < 0 || __os_sys_flock(fd, LOCK_EX_N) != 0)
        return -1;
    int copy = dup(fd);
    if (copy < 0) {
        close(fd);
        return -1;
    }
    close(fd); /* lock must survive because copy is the same OFD */
    int pid = fork();
    if (pid == 0) {
        int child = open(path, O_RDWR, 0);
        int result = child < 0 ? -2 :
                     __os_sys_flock(child, LOCK_EX_N | LOCK_NB_N);
        if (child >= 0) close(child);
        printf("flock_dup_survives=%d\n", result);
        exit(result == OS_ERR_AGAIN ? 0 : 1);
    }
    if (pid < 0 || wait_exit(pid) != 0) {
        close(copy);
        return -1;
    }
    close(copy);
    pid = fork();
    if (pid == 0) {
        int child = open(path, O_RDWR, 0);
        int result = child < 0 ? -2 :
                     __os_sys_flock(child, LOCK_EX_N | LOCK_NB_N);
        if (child >= 0) close(child);
        printf("flock_after_final_close=%d\n", result);
        exit(result == 0 ? 0 : 1);
    }
    if (pid < 0 || wait_exit(pid) != 0)
        return -1;
    printf("flock dup/final-close: PASS\n");
    return 0;
}

static int test_record_getlk_and_block(void)
{
    int fd = open(path, O_RDWR, 0);
    if (fd < 0)
        return -1;
    struct flock_native lock;
    memset(&lock, 0, sizeof(lock));
    lock.l_type = F_WRLCK_N;
    lock.l_whence = SEEK_SET;
    lock.l_start = 0;
    lock.l_len = 1024;
    if (__os_sys_fcntl(fd, F_SETLK_N, &lock) != 0) {
        close(fd);
        return -1;
    }

    int ppid = __os_sys_getppid();
    int pid = fork();
    if (pid == 0) {
        int child = open(path, O_RDWR, 0);
        struct flock_native query = lock;
        int getlk = child < 0 ? -2 :
                     __os_sys_fcntl(child, F_GETLK_N, &query);
        int blocked = child < 0 ? -2 :
                      __os_sys_fcntl(child, F_SETLKW_N, &query);
        if (child >= 0) close(child);
        printf("getlk=%d type=%d lockpid=%d ppid=%d setlkw=%d\n",
               getlk, query.l_type, query.l_pid, ppid, blocked);
        exit(getlk == 0 && query.l_type == F_WRLCK_N &&
             query.l_pid != 0 && blocked == 0 ? 0 : 1);
    }
    if (pid < 0) {
        close(fd);
        return -1;
    }
    /* Confirm the child really blocked before releasing the lock. */
    sleep_ms(200);
    int status = 0;
    if (waitpid_nonblock(pid, &status) != 0) {
        close(fd);
        return -1;
    }
    close(fd);
    if (wait_exit(pid) != 0)
        return -1;
    printf("record F_GETLK/F_SETLKW: PASS\n");
    return 0;
}

int main(char *argv[])
{
    if (argv && argv[0]) {
        printf("locktest\n");
        return 1;
    }
    if (write_file() != 0) {
        printf("locktest: write setup failed\n");
        return 1;
    }
    if (test_flock() != 0 || test_flock_shared() != 0 ||
        test_flock_dup_final_close() != 0 ||
        test_record_disjoint() != 0 ||
        test_record_close_release() != 0 ||
        test_record_getlk_and_block() != 0) {
        printf("LOCKTEST: FAIL\n");
        return 1;
    }
    printf("LOCKTEST: PASS\n");
    return 0;
}
