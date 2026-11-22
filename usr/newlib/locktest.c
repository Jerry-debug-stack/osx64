#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *path = "/root/locktest.dat";

static int write_file(void)
{
    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (fd < 0)
        return -1;
    char block[1024];
    memset(block, 0x5a, sizeof(block));
    if (write(fd, block, sizeof(block)) != (ssize_t)sizeof(block)) {
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

static int child_wait_status(pid_t pid, int expected)
{
    int status = 0;
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    return WIFEXITED(status) && WEXITSTATUS(status) == expected ? 0 : -1;
}

static int test_flock(void)
{
    int fd = open(path, O_RDWR);
    if (fd < 0 || flock(fd, LOCK_EX) != 0) {
        if (fd >= 0) close(fd);
        return -1;
    }

    pid_t pid = fork();
    if (pid == 0) {
        int child_fd = open(path, O_RDWR);
        int result = child_fd < 0 ? -2 :
                     flock(child_fd, LOCK_EX | LOCK_NB);
        if (child_fd >= 0) close(child_fd);
        printf("flock_child_ex_conflict=%d\n", result);
        _exit(result == -1 && errno == EWOULDBLOCK ? 0 : 1);
    }
    if (pid < 0 || child_wait_status(pid, 0) != 0) {
        flock(fd, LOCK_UN);
        close(fd);
        return -1;
    }

    if (flock(fd, LOCK_UN) != 0) {
        close(fd);
        return -1;
    }
    close(fd);
    printf("flock EX/NB conflict: PASS\n");
    return 0;
}

static int test_record_disjoint(void)
{
    int fd = open(path, O_RDWR);
    if (fd < 0)
        return -1;

    struct flock parent_lock;
    memset(&parent_lock, 0, sizeof(parent_lock));
    parent_lock.l_type = F_WRLCK;
    parent_lock.l_whence = SEEK_SET;
    parent_lock.l_start = 0;
    parent_lock.l_len = 1024;
    if (fcntl(fd, F_SETLK, &parent_lock) != 0) {
        close(fd);
        return -1;
    }

    pid_t pid = fork();
    if (pid == 0) {
        int child_fd = open(path, O_RDWR);
        struct flock child_lock = parent_lock;
        child_lock.l_start = 1024;
        int disjoint = child_fd < 0 ? -2 :
                       fcntl(child_fd, F_SETLK, &child_lock);
        struct flock overlap = parent_lock;
        overlap.l_start = 0;
        overlap.l_len = 2048;
        int conflict = child_fd < 0 ? -2 :
                       fcntl(child_fd, F_SETLK, &overlap);
        if (child_fd >= 0) close(child_fd);
        printf("record_disjoint=%d record_overlap=%d\n",
               disjoint, conflict);
        _exit(disjoint == 0 && conflict == -1 &&
              errno == EWOULDBLOCK ? 0 : 1);
    }
    if (pid < 0 || child_wait_status(pid, 0) != 0) {
        close(fd);
        return -1;
    }
    close(fd);
    printf("record disjoint/overlap: PASS\n");
    return 0;
}

static int test_record_close_release(void)
{
    int first = open(path, O_RDWR);
    int second = open(path, O_RDWR);
    if (first < 0 || second < 0) {
        if (first >= 0) close(first);
        if (second >= 0) close(second);
        return -1;
    }

    struct flock lock;
    memset(&lock, 0, sizeof(lock));
    lock.l_type = F_WRLCK;
    lock.l_whence = SEEK_SET;
    lock.l_start = 0;
    lock.l_len = 1024;
    if (fcntl(first, F_SETLK, &lock) != 0) {
        close(first);
        close(second);
        return -1;
    }
    /* POSIX: closing either descriptor releases this process's locks. */
    close(second);

    pid_t pid = fork();
    if (pid == 0) {
        int child_fd = open(path, O_RDWR);
        int result = child_fd < 0 ? -2 :
                     fcntl(child_fd, F_SETLK, &lock);
        if (child_fd >= 0) close(child_fd);
        printf("record_after_other_close=%d\n", result);
        _exit(result == 0 ? 0 : 1);
    }
    if (pid < 0 || child_wait_status(pid, 0) != 0) {
        close(first);
        return -1;
    }
    close(first);
    printf("record close-release: PASS\n");
    return 0;
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    if (write_file() != 0) {
        printf("locktest: 无法创建测试文件\n");
        return 1;
    }
    if (test_flock() != 0 || test_record_disjoint() != 0 ||
        test_record_close_release() != 0) {
        printf("LOCKTEST: FAIL\n");
        return 1;
    }
    printf("LOCKTEST: PASS\n");
    return 0;
}
