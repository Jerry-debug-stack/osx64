#include "sysapi.h"
#include "uconst.h"
#include "uenv.h"
#include "uprintf.h"
#include "dirent_iter.h"
#include "ustring.h"
#include "release_select.h"
#include "archive.h"

#define SOURCE_ROOT "/run/os"
#define DISK_ROOT RELEASE_STORE "/fallback"
#define BOOT_CONFIG "/boot/boot.cfg"
#define BOOT_CONFIG_NEXT "/boot/.boot.cfg.next"
#define BOOT_KERNELS "/boot/kernels"
#define COPY_DEPTH_MAX 16

static int absent(const char *path);

static int path_join(char *out, size_t capacity, const char *base,
                     const char *name)
{
    size_t a = strlen(base), b = strlen(name);
    if (!b || a + b + 2 > capacity) return -1;
    memcpy(out, base, a);
    out[a] = '/';
    memcpy(out + a + 1, name, b + 1);
    return 0;
}

static void format_id(char id[16], uint32_t number)
{
    static const char hex[] = "0123456789abcdef";
    id[0] = 'v';
    for (unsigned i = 0; i < 8; i++)
        id[i + 1] = hex[(number >> (28 - 4 * i)) & 15];
    id[9] = 0;
}

static uint32_t id_number(const char *id)
{
    if (!release_id_valid(id) || id[0] != 'v') return 0;
    uint32_t number = 0;
    for (unsigned i = 1; i < RELEASE_ID_LENGTH; i++) {
        char ch = id[i];
        number = (number << 4) | (ch <= '9' ? ch - '0' : ch - 'a' + 10);
    }
    return number;
}

static int read_exact_file(const char *path, void *buffer, size_t size)
{
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) return -1;
    char extra;
    int valid = read(fd, buffer, size) == (ssize_t)size &&
                read(fd, &extra, 1) == 0;
    close(fd);
    return valid ? 0 : -1;
}

static int regular_file(const char *path)
{
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) return 0;
    stat_t st;
    int result = fstat(fd, &st) == 0 && S_ISREG(st.mode);
    close(fd);
    return result;
}

static int grub_ready(void)
{
    int fd = open("/boot/grub/grub.cfg", O_RDONLY, 0);
    if (fd < 0) return 0;
    char text[4097];
    ssize_t n = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (n <= 0 || n >= (ssize_t)sizeof(text) - 1) return 0;
    text[n] = 0;
    return strstr(text, "source /boot.cfg") != NULL &&
           strstr(text, "/kernels/$os_release/kernel.elf") != NULL;
}

static int release_ready_in(const char *store, const char *id, char root[80])
{
    char path[100], marker[RELEASE_ID_LENGTH + 1];
    if (path_join(root, 80, store, id) != 0 ||
        path_join(path, sizeof(path), root, ".release-ready") != 0 ||
        read_exact_file(path, marker, sizeof(marker)) != 0 ||
        memcmp(marker, id, RELEASE_ID_LENGTH) != 0 ||
        marker[RELEASE_ID_LENGTH] != '\n' ||
        path_join(path, sizeof(path), root, "bin/bash") != 0 ||
        !regular_file(path) ||
        path_join(path, sizeof(path), root, "kernel.elf") != 0 ||
        !regular_file(path))
        return 0;
    u_format(path, sizeof(path), BOOT_KERNELS "/%s/kernel.elf", id);
    return regular_file(path);
}

static int release_root(const char *id, char root[80])
{
    if (strcmp(id, "fallback") == 0) {
        strcpy(root, DISK_ROOT);
        return regular_file(DISK_ROOT "/bin/bash") &&
               regular_file(BOOT_KERNELS "/fallback/kernel.elf");
    }
    if (!release_id_valid(id)) return 0;
    return release_ready_in(RELEASE_STORE, id, root);
}

static int release_ready(const char *id)
{
    char root[80];
    return release_root(id, root);
}

static void boot_selection(char id[16])
{
    strcpy(id, "fallback");
    char text[48];
    int fd = open(BOOT_CONFIG, O_RDONLY, 0);
    if (fd < 0) return;
    ssize_t n = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (n <= 0 || n >= (ssize_t)sizeof(text)) return;
    text[n] = 0;
    static const char prefix[] = "set os_release=";
    size_t prefix_size = sizeof(prefix) - 1;
    if ((size_t)n <= prefix_size + 1 ||
        strncmp(text, prefix, prefix_size) != 0 || text[n - 1] != '\n')
        return;
    text[n - 1] = 0;
    const char *candidate = text + prefix_size;
    if ((strcmp(candidate, "fallback") == 0 ||
         (strlen(candidate) == RELEASE_ID_LENGTH &&
          release_id_valid(candidate))) && strlen(candidate) < 16)
        strcpy(id, candidate);
}

static void running_release(char id[16])
{
    id[0] = 0;
    char target[96];
    ssize_t n = readlink(SOURCE_ROOT, target, sizeof(target) - 1);
    if (n > 0 && n < (ssize_t)sizeof(target)) {
        target[n] = 0;
        static const char prefix[] = RELEASE_STORE "/";
        if (strncmp(target, prefix, sizeof(prefix) - 1) == 0) {
            const char *candidate = target + sizeof(prefix) - 1;
            if ((strcmp(candidate, "fallback") == 0 ||
                 release_id_valid(candidate)) && strlen(candidate) < 16) {
                strcpy(id, candidate);
                return;
            }
        }
    }
    const char *env = getenv("OS_RELEASE");
    if (env && strlen(env) < 16) strcpy(id, env);
}

static int write_all(int fd, const void *data, size_t length)
{
    const char *bytes = data;
    while (length) {
        ssize_t n = write(fd, bytes, length);
        if (n <= 0) return -1;
        bytes += n;
        length -= (size_t)n;
    }
    return 0;
}

static int select_release(const char *id)
{
    if ((strcmp(id, "fallback") != 0 && !release_id_valid(id)) ||
        !release_ready(id)) {
        dprintf(2, "osctl: release %s is not complete\n", id);
        return -1;
    }
    if (!grub_ready()) {
        dprintf(2, "osctl: BOOT needs the version-aware GRUB menu\n");
        return -1;
    }
    /* The static GRUB menu retains an independent fallback entry. A torn or
     * absent selector therefore boots fallback rather than a mixed release. */
    (void)unlink(BOOT_CONFIG_NEXT);
    int fd = open(BOOT_CONFIG_NEXT, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) return -1;
    char line[40];
    int bytes = u_format(line, sizeof(line), "set os_release=%s\n", id);
    int result = bytes > 0 && bytes < (int)sizeof(line) ?
                 write_all(fd, line, bytes) : -1;
    if (close(fd) != 0) result = -1;
    if (result != 0 || sync() != 0) return -1;
    if (unlink(BOOT_CONFIG) != 0 && !absent(BOOT_CONFIG)) return -1;
    if (rename(BOOT_CONFIG_NEXT, BOOT_CONFIG) != 0 || sync() != 0) return -1;
    printf("osctl: next disk boot selects %s\n", id);
    return 0;
}

static int valid_entry(const dirent_t *de, size_t capacity)
{
    size_t header = offsetof(dirent_t, d_name);
    if (de->d_reclen <= header || de->d_reclen > capacity) return 0;
    size_t limit = de->d_reclen - header;
    for (size_t i = 0; i < limit; i++) {
        if (de->d_name[i] == '/') return 0;
        if (de->d_name[i] == 0) return i > 0;
    }
    return 0;
}

static int copy_file(const char *source, const char *target, uint32_t mode)
{
    int from = open(source, O_RDONLY, 0);
    if (from < 0) return -1;
    int to = open(target, O_WRONLY | O_CREAT | O_EXCL, mode & 0777);
    if (to < 0) { close(from); return -1; }
    char buf[4096];
    int result = 0;
    for (;;) {
        ssize_t n = read(from, buf, sizeof(buf));
        if (n < 0) { result = -1; break; }
        if (n == 0) break;
        if (write_all(to, buf, (size_t)n) != 0) { result = -1; break; }
    }
    if (close(to) != 0) result = -1;
    if (result == 0 && lseek(from, 0, SEEK_SET) != 0) result = -1;
    int check = result == 0 ? open(target, O_RDONLY, 0) : -1;
    if (result == 0 && check < 0) result = -1;
    if (result == 0) {
        char copied[4096];
        for (;;) {
            ssize_t n = read(from, buf, sizeof(buf));
            ssize_t m = read(check, copied, sizeof(copied));
            if (n < 0 || m != n || (n > 0 && memcmp(buf, copied, n) != 0)) {
                result = -1;
                break;
            }
            if (n == 0) break;
        }
    }
    if (check >= 0) close(check);
    close(from);
    return result;
}

static int stage_kernel(const char *root, const char *id)
{
    char source[100], directory[100], target[120];
    if (path_join(source, sizeof(source), root, "kernel.elf") != 0 ||
        !regular_file(source)) return -1;
    int fd = open(BOOT_KERNELS, O_RDONLY | O_DIRECTORY, 0);
    if (fd < 0) {
        if (mkdir(BOOT_KERNELS, 0755) != 0) return -1;
    } else close(fd);
    u_format(directory, sizeof(directory), BOOT_KERNELS "/%s", id);
    if (mkdir(directory, 0755) != 0) return -1;
    if (path_join(target, sizeof(target), directory, "kernel.elf") != 0 ||
        copy_file(source, target, 0644) != 0 || sync() != 0)
        return -1;
    return 0;
}

static int copy_tree(const char *source, const char *target, unsigned depth)
{
    if (depth > COPY_DEPTH_MAX) return -1;
    stat_t st;
    if (lstat(source, &st) != 0) return -1;
    if (S_ISLNK(st.mode)) {
        char link_target[256];
        ssize_t n = readlink(source, link_target, sizeof(link_target) - 1);
        if (n <= 0 || n >= (ssize_t)sizeof(link_target) - 1) return -1;
        link_target[n] = 0;
        return symlink(link_target, target);
    }
    if (S_ISREG(st.mode)) {
        return copy_file(source, target, st.mode);
    }
    if (!S_ISDIR(st.mode) || mkdir(target, st.mode & 0777) != 0) return -1;
    int fd = open(source, O_RDONLY | O_DIRECTORY, 0);
    if (fd < 0) return -1;
    dirent_iter_t iterator;
    dirent_iter_init(&iterator, fd);
    int result = 0;
    dirent_t *de;
    while ((de = dirent_iter_next(&iterator)) != NULL) {
        if (!valid_entry(de, de->d_reclen)) {
            result = -1; break;
        }
        if (strcmp(de->d_name, ".") == 0 ||
            strcmp(de->d_name, "..") == 0) continue;
        char child_source[256], child_target[256];
        if (path_join(child_source, sizeof(child_source), source,
                      de->d_name) != 0 ||
            path_join(child_target, sizeof(child_target), target,
                      de->d_name) != 0 ||
            copy_tree(child_source, child_target, depth + 1) != 0) {
            result = -1;
            break;
        }
    }
    if (iterator.error < 0) result = -1;
    close(fd);
    return result;
}

static int create_ready(const char *root, const char *id)
{
    char path[100], marker[RELEASE_ID_LENGTH + 1];
    if (path_join(path, sizeof(path), root, ".release-ready") != 0)
        return -1;
    memcpy(marker, id, RELEASE_ID_LENGTH);
    marker[RELEASE_ID_LENGTH] = '\n';
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) return -1;
    int result = write_all(fd, marker, sizeof(marker));
    if (close(fd) != 0) result = -1;
    return result;
}

static int next_id_from_store(const char *path, uint32_t *candidate)
{
    int store = open(path, O_RDONLY | O_DIRECTORY, 0);
    if (store < 0) return 0;
    dirent_iter_t iterator;
    dirent_iter_init(&iterator, store);
    dirent_t *de;
    while ((de = dirent_iter_next(&iterator)) != NULL) {
        if (!valid_entry(de, de->d_reclen)) {
            close(store); return -1;
        }
        uint32_t number = id_number(de->d_name);
        if (number >= *candidate) *candidate = number + 1;
    }
    if (iterator.error < 0) { close(store); return -1; }
    close(store);
    return 0;
}

static int new_release(char id[16], char target[80])
{
    int store = open(RELEASE_STORE, O_RDONLY | O_DIRECTORY, 0);
    if (store < 0) {
        if (mkdir(RELEASE_STORE, 0755) != 0) return -1;
    } else close(store);
    uint32_t candidate = 1;
    if (next_id_from_store(RELEASE_STORE, &candidate) != 0) return -1;
    if (!candidate) return -1;
    while (candidate) {
        format_id(id, candidate);
        if (path_join(target, 80, RELEASE_STORE, id) != 0)
            return -1;
        int fd = open(target, O_RDONLY, 0);
        if (fd < 0) break;
        close(fd);
        candidate++;
    }
    if (!candidate) return -1;
    return 0;
}

static int install(char installed[16])
{
    const char *root = getenv("OS_ROOT");
    if (!root || strcmp(root, SOURCE_ROOT) != 0) {
        dprintf(2, "osctl: active userspace is not /run/os\n");
        return -1;
    }
    if (!regular_file(SOURCE_ROOT "/bin/bash") ||
        !regular_file(SOURCE_ROOT "/kernel.elf") ||
        !regular_file("/boot/grub/grub.cfg")) return -1;
    char id[16], target[80];
    if (new_release(id, target)) return -1;
    printf("osctl: copying %s to %s\n", SOURCE_ROOT, target);
    if (copy_tree(SOURCE_ROOT, target, 0) != 0 || sync() != 0 ||
        stage_kernel(target, id) != 0 ||
        create_ready(target, id) != 0 || sync() != 0) {
        dprintf(2, "osctl: install incomplete; existing selection unchanged\n");
        return -1;
    }
    if (installed) strcpy(installed, id);
    printf("osctl: installed %s; run 'osctl use %s' to select it\n", id, id);
    return 0;
}

static int remove_tree(const char *path, unsigned depth);

static int absent(const char *path)
{
    int fd = open(path, O_RDONLY | O_NOFOLLOW, 0);
    if (fd >= 0) { close(fd); return 0; }
    return fd == OS_ERR_NOT_FOUND;
}

static int install_root(void)
{
    char id[16];
    return install(id) == 0 ? select_release(id) : -1;
}

static int install_archive(const char *source)
{
    if (archive_process(source, NULL, 0) != 0) {
        dprintf(2, "osctl: invalid or incomplete archive\n");
        return -1;
    }
    char id[16], target[80];
    if (new_release(id, target) != 0 || mkdir(target, 0755) != 0)
        return -1;
    printf("osctl: extracting %s to %s\n", source, target);
    if (archive_process(source, target, 1) != 0 || sync() != 0 ||
        stage_kernel(target, id) != 0 ||
        create_ready(target, id) != 0 || sync() != 0) {
        dprintf(2, "osctl: install incomplete; existing selection unchanged\n");
        if (remove_tree(target, 0) != 0)
            dprintf(2, "osctl: incomplete directory %s needs removal\n", target);
        return -1;
    }
    printf("osctl: installed %s; run 'osctl use %s' to select it\n", id, id);
    return 0;
}

static int status_store(const char *store, const char *label)
{
    int fd = open(store, O_RDONLY | O_DIRECTORY, 0);
    if (fd < 0) return 0;
    dirent_iter_t iterator;
    dirent_iter_init(&iterator, fd);
    dirent_t *de;
    while ((de = dirent_iter_next(&iterator)) != NULL) {
        if (!valid_entry(de, de->d_reclen)) {
            close(fd); return -1;
        }
        if (release_id_valid(de->d_name) && de->d_name[0] == 'v') {
            char root[80];
            printf("%s %s: %s\n", label, de->d_name,
                   release_ready_in(store, de->d_name, root) ?
                   "ready" : "incomplete");
        }
    }
    if (iterator.error < 0) { close(fd); return -1; }
    close(fd);
    return 0;
}

static int status(void)
{
    char selected[16];
    char running[16];
    boot_selection(selected);
    running_release(running);
    printf("next disk boot: %s\n", selected);
    if (running[0]) printf("running: %s\n", running);
    return status_store(RELEASE_STORE, "release");
}

static void list_entry(const char *id, const char *selected,
                       const char *running)
{
    char path[80];
    if (!release_root(id, path)) return;
    printf("%s %s%s\n", strcmp(id, selected) == 0 ? "*" : " ", id,
           running && strcmp(id, running) == 0 ? " (running)" : "");
}

static int list_store(const char *store, const char *selected,
                      const char *running)
{
    int fd = open(store, O_RDONLY | O_DIRECTORY, 0);
    if (fd < 0) return 0;
    dirent_iter_t iterator;
    dirent_iter_init(&iterator, fd);
    dirent_t *de;
    while ((de = dirent_iter_next(&iterator)) != NULL) {
        if (!valid_entry(de, de->d_reclen)) {
            close(fd); return -1;
        }
        if (de->d_name[0] == 'v' && release_id_valid(de->d_name))
            list_entry(de->d_name, selected, running);
    }
    if (iterator.error < 0) { close(fd); return -1; }
    close(fd);
    return 0;
}

static int list(void)
{
    char selected[16];
    char running[16];
    boot_selection(selected);
    running_release(running);
    printf("available disk releases (* next disk boot):\n");
    list_entry("fallback", selected, running);
    return list_store(RELEASE_STORE, selected, running);
}

static int rollback(void)
{
    return select_release("fallback");
}

static int remove_tree(const char *path, unsigned depth)
{
    if (depth > COPY_DEPTH_MAX) return -1;
    stat_t st;
    if (lstat(path, &st) != 0) return -1;
    if (S_ISREG(st.mode) || S_ISLNK(st.mode)) return unlink(path);
    if (!S_ISDIR(st.mode)) return -1;
    int fd;
    for (;;) {
        fd = open(path, O_RDONLY | O_DIRECTORY, 0);
        if (fd < 0) return -1;
        dirent_iter_t iterator;
        dirent_iter_init(&iterator, fd);
        dirent_t *de;
        char child[256] = {0};
        int result = 0;
        while ((de = dirent_iter_next(&iterator)) != NULL) {
            if (!valid_entry(de, de->d_reclen)) {
                result = -1; break;
            }
            if (strcmp(de->d_name, ".") == 0 ||
                strcmp(de->d_name, "..") == 0) continue;
            result = path_join(child, sizeof(child), path, de->d_name);
            break;
        }
        if (iterator.error < 0) result = -1;
        close(fd);
        if (result != 0) return -1;
        if (!child[0]) return rmdir(path);
        if (remove_tree(child, depth + 1) != 0) return -1;
    }
}

static int remove_release(const char *id)
{
    if (!release_id_valid(id) || id[0] != 'v') return -1;
    char selected[16];
    boot_selection(selected);
    if (strcmp(selected, id) == 0) {
        dprintf(2, "osctl: %s is selected for the next boot\n", id);
        return -1;
    }
    char path[80];
    if (path_join(path, sizeof(path), RELEASE_STORE, id) != 0) return -1;
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) {
        dprintf(2, "osctl: %s is not in the new release store\n", id);
        return -1;
    }
    close(fd);
    char running[16];
    running_release(running);
    if (strcmp(running, id) == 0) return -1;
    char boot_path[100];
    u_format(boot_path, sizeof(boot_path), BOOT_KERNELS "/%s", id);
    if (remove_tree(path, 0) != 0 ||
        (!absent(boot_path) && remove_tree(boot_path, 0) != 0) ||
        sync() != 0) return -1;
    printf("osctl: removed %s\n", id);
    return 0;
}

int main(char *argv[])
{
    if (!argv || !argv[0]) {
        dprintf(2, "usage: osctl list | status | install | install-root | install-archive FILE | use ID | rollback | remove ID\n");
        exit(2);
    }
    int result = -1;
    if (strcmp(argv[0], "list") == 0 && !argv[1]) result = list();
    else if (strcmp(argv[0], "status") == 0 && !argv[1]) result = status();
    else if (strcmp(argv[0], "install") == 0 && !argv[1]) result = install(NULL);
    else if (strcmp(argv[0], "install-root") == 0 && !argv[1])
        result = install_root();
    else if (strcmp(argv[0], "install-archive") == 0 && argv[1] && !argv[2])
        result = install_archive(argv[1]);
    else if (strcmp(argv[0], "use") == 0 && argv[1] && !argv[2])
        result = select_release(argv[1]);
    else if (strcmp(argv[0], "rollback") == 0 && !argv[1])
        result = rollback();
    else if (strcmp(argv[0], "remove") == 0 && argv[1] && !argv[2])
        result = remove_release(argv[1]);
    else {
        dprintf(2, "usage: osctl list | status | install | install-root | install-archive FILE | use ID | rollback | remove ID\n");
        exit(2);
    }
    if (result != 0) dprintf(2, "osctl: operation failed\n");
    exit(result == 0 ? 0 : 1);
}
