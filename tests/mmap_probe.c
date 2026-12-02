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

    int source = open("/mnt/triple/mapdata", O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (source < 0 || lseek(source, 4096, SEEK_SET) != 4096 ||
        write(source, "snapshot", 8) != 8) return 1;
    off_t old_pos = lseek(source, 0, SEEK_CUR);
    char *private_file = mmap(NULL, 8, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE, source, 4096);
    char *two_pages = mmap(NULL, 4096 + 8, PROT_READ,
                            MAP_PRIVATE, source, 0);
    char *tail = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, source, 4096);
    if (private_file == MAP_FAILED ||
        two_pages == MAP_FAILED || tail == MAP_FAILED ||
        tail[8] != 0 || tail[4095] != 0 ||
        two_pages[0] != 0 ||
        two_pages[4095] != 0 ||
        memcmp(two_pages + 4096, "snapshot", 8) != 0 ||
        memcmp(private_file, "snapshot", 8) != 0 ||
        lseek(source, 0, SEEK_CUR) != old_pos) return 1;
    char *shared_file = mmap(NULL, 8, PROT_READ, MAP_SHARED,
                             source, 4096);
    if (shared_file == MAP_FAILED ||
        memcmp(shared_file, "snapshot", 8) != 0 ||
        munmap(shared_file, 8)) return 1;
    errno = 0;
    if (mmap(NULL, 8192, PROT_READ, MAP_PRIVATE, source, 4096) != MAP_FAILED ||
        errno != EINVAL) return 1;
    close(source);
    private_file[0] = 'P';
    source = open("/mnt/triple/mapdata", O_RDWR);
    char disk_byte = 0;
    if (source < 0 || lseek(source, 4096, SEEK_SET) != 4096 ||
        read(source, &disk_byte, 1) != 1 || disk_byte != 's' ||
        ftruncate(source, 0) != 0 || private_file[0] != 'P' ||
        private_file[7] != 't' || two_pages[4096] != 's' ||
        tail[0] != 's') return 1;
    close(source);
    if (munmap(private_file, 8) || munmap(two_pages, 4096 + 8) ||
        munmap(tail, 4096)) return 1;
    puts("mmap private file: OK");
    char hex[32];
    snprintf(hex, sizeof(hex), "%lx", (unsigned long)base);
    char *args[] = { argv[0], "exec-check", hex, NULL };
    execv(argv[0], args);
    perror("execv");
    return 1;
}
