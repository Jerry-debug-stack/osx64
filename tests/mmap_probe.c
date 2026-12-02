/* Standalone QEMU probe; link against the newlib target objects. */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "exec-check") == 0) {
        uintptr_t old = strtoull(argv[2], NULL, 16);
        char *new_map = mmap((void *)old, 4096, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        int okay = new_map == (char *)old && new_map[0] == 0;
        if (new_map != MAP_FAILED) munmap(new_map, 4096);
        puts(okay ? "mmap exec: OK" : "mmap exec: FAIL");
        return !okay;
    }
    if (argc != 1) return 2;
    char *base = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) { perror("mmap"); return 1; }
    if (base[0] || base[2 * 4096]) return 1;
    base[0] = 'P';
    base[2 * 4096] = 'Z';
    int child = fork();
    if (child < 0) return 1;
    if (!child) {
        if (base[0] != 'P' || base[2 * 4096] != 'Z') _exit(1);
        base[0] = 'C';
        _exit(base[0] == 'C' ? 0 : 1);
    }
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0 || base[0] != 'P') return 1;
    if (munmap(base + 4096, 4096)) return 1;
    errno = 0;
    if (write(1, base + 4096, 1) != -1 || errno != EFAULT) return 1;
    char *middle = mmap(base + 4096, 4096, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (middle != base + 4096 || middle[0] != 0) return 1;
    if (base[0] != 'P' || base[2 * 4096] != 'Z') return 1;
    if (munmap(base, 3 * 4096)) return 1;
    errno = 0;
    if (write(1, base, 1) != -1 || errno != EFAULT) return 1;
    char *read_only = mmap(NULL, 4096, PROT_READ,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (read_only == MAP_FAILED || read_only[0] != 0) return 1;
    int self = open(argv[0], O_RDONLY);
    if (self < 0) return 1;
    errno = 0;
    if (read(self, read_only, 1) != -1 || errno != EFAULT) return 1;
    close(self);
    if (munmap(read_only, 4096)) return 1;
    char *guard = mmap(NULL, 4096, PROT_NONE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (guard == MAP_FAILED) return 1;
    errno = 0;
    if (write(1, guard, 1) != -1 || errno != EFAULT) return 1;
    if (munmap(guard, 4096)) return 1;
    /* The range is virtual and nearly empty; unmap should skip absent PTEs. */
    size_t sparse_size = (size_t)1 << 40;
    void *sparse = mmap(NULL, sparse_size, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (sparse == MAP_FAILED || munmap(sparse, sparse_size)) return 1;
    char hex[32];
    snprintf(hex, sizeof(hex), "%lx", (unsigned long)base);
    char *args[] = { argv[0], "exec-check", hex, NULL };
    execv(argv[0], args);
    perror("execv");
    return 1;
}
