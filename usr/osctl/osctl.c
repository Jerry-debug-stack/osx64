#include "sysapi.h"
#include "uconst.h"
#include "uenv.h"
#include "uprintf.h"
#include "dirent_iter.h"
#include "ustring.h"
#include "release_select.h"
#include "archive.h"

#define SOURCE_ROOT "/run/os"
#define DISK_ROOT "/root/os"
#define NEXT_ROOT RELEASE_META "/install-next"
#define PREVIOUS_ROOT RELEASE_META "/install-previous"
#define COPY_DEPTH_MAX 16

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

static int read_record(unsigned slot, release_record_t *record)
{
    const char *path = slot ? RELEASE_SELECT_1 : RELEASE_SELECT_0;
    return read_exact_file(path, record, sizeof(*record)) == 0 &&
           release_record_valid(record) ? 0 : -1;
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

static int release_ready_in(const char *store, const char *id, char root[80])
{
    char path[100], marker[RELEASE_ID_LENGTH + 1];
    if (path_join(root, 80, store, id) != 0 ||
        path_join(path, sizeof(path), root, ".release-ready") != 0 ||
        read_exact_file(path, marker, sizeof(marker)) != 0 ||
        memcmp(marker, id, RELEASE_ID_LENGTH) != 0 ||
        marker[RELEASE_ID_LENGTH] != '\n' ||
        path_join(path, sizeof(path), root, "bin/bash") != 0)
        return 0;
    return regular_file(path);
}

static int release_root(const char *id, char root[80])
{
    if (strcmp(id, "legacy") == 0) {
        strcpy(root, "/root/os");
        return regular_file("/root/os/bin/bash");
    }
    if (!release_id_valid(id)) return 0;
    return release_ready_in(RELEASE_STORE, id, root);
}

static int release_ready(const char *id)
{
    char root[80];
    return release_root(id, root);
}

static int ensure_meta(void)
{
    int fd = open(RELEASE_META, O_RDONLY | O_DIRECTORY, 0);
    if (fd >= 0) { close(fd); return 0; }
    return mkdir(RELEASE_META, 0755);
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
    if (!release_id_valid(id) || !release_ready(id)) {
        dprintf(2, "osctl: release %s is not complete\n", id);
        return -1;
    }
    if (ensure_meta() != 0) return -1;
    release_record_t old[2];
    int valid[2] = {read_record(0, &old[0]) == 0,
                    read_record(1, &old[1]) == 0};
    uint32_t latest = 0;
    for (unsigned i = 0; i < 2; i++)
        if (valid[i] && old[i].generation > latest)
            latest = old[i].generation;
    if (latest == UINT32_MAX) return -1;
    unsigned target = !valid[0] ? 0 : !valid[1] ? 1 :
                      old[0].generation <= old[1].generation ? 0 : 1;
    release_record_t next = {0};
    next.magic = RELEASE_MAGIC;
    next.generation = latest + 1;
    memcpy(next.id, id, strlen(id));
    next.checksum = release_checksum(&next);
    const char *path = target ? RELEASE_SELECT_1 : RELEASE_SELECT_0;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    int result = write_all(fd, &next, sizeof(next));
    if (close(fd) != 0) result = -1;
    if (result != 0 || sync() != 0) return -1;
    printf("osctl: next disk boot selects %s (generation %u)\n",
           id, next.generation);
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

static int copy_tree(const char *source, const char *target, unsigned depth)
{
    if (depth > COPY_DEPTH_MAX) return -1;
    int fd = open(source, O_RDONLY, 0);
    if (fd < 0) return -1;
    stat_t st;
    if (fstat(fd, &st) != 0) { close(fd); return -1; }
    if (S_ISREG(st.mode)) {
        close(fd);
        return copy_file(source, target, st.mode);
    }
    if (!S_ISDIR(st.mode) || mkdir(target, st.mode & 0777) != 0) {
        close(fd);
        return -1;
    }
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
    if (ensure_meta() != 0) return -1;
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

static int install(void)
{
    const char *root = getenv("OS_ROOT");
    if (!root || strcmp(root, SOURCE_ROOT) != 0) {
        dprintf(2, "osctl: boot with user=module before installing\n");
        return -1;
    }
    if (!regular_file(SOURCE_ROOT "/bin/bash")) return -1;
    char id[16], target[80];
    if (new_release(id, target)) return -1;
    printf("osctl: copying %s to %s\n", SOURCE_ROOT, target);
    if (copy_tree(SOURCE_ROOT, target, 0) != 0 || sync() != 0 ||
        create_ready(target, id) != 0 || sync() != 0) {
        dprintf(2, "osctl: install incomplete; existing selection unchanged\n");
        return -1;
    }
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

/* Keep the disk layout at /root/os. The old tree exists only during the
 * switch; early boot restores it if power is lost between the renames. */
static int install_root(void)
{
    const char *root = getenv("OS_ROOT");
    if (!root || strcmp(root, SOURCE_ROOT) != 0 ||
        !regular_file(SOURCE_ROOT "/bin/bash")) {
        dprintf(2, "osctl: install-root requires a PXE RAM user bundle\n");
        return -1;
    }
    if (ensure_meta() != 0) {
        dprintf(2, "osctl: cannot prepare %s\n", RELEASE_META);
        return -1;
    }
    if (!absent(NEXT_ROOT) || !absent(PREVIOUS_ROOT)) {
        dprintf(2, "osctl: staged or previous root already exists\n");
        return -1;
    }
    printf("osctl: copying %s to %s\n", SOURCE_ROOT, NEXT_ROOT);
    if (copy_tree(SOURCE_ROOT, NEXT_ROOT, 0) != 0 || sync() != 0 ||
        !regular_file(NEXT_ROOT "/bin/bash")) {
        dprintf(2, "osctl: copy failed; disk root unchanged\n");
        if (!absent(NEXT_ROOT) && remove_tree(NEXT_ROOT, 0) != 0)
            dprintf(2, "osctl: incomplete %s needs removal\n", NEXT_ROOT);
        return -1;
    }
    if (rename(DISK_ROOT, PREVIOUS_ROOT) != 0) {
        dprintf(2, "osctl: cannot move current disk root\n");
        (void)remove_tree(NEXT_ROOT, 0);
        return -1;
    }
    /* Make the recovery tree durable before moving the new tree into place. */
    if (sync() != 0) {
        dprintf(2, "osctl: cannot sync previous root\n");
        if (rename(PREVIOUS_ROOT, DISK_ROOT) != 0)
            dprintf(2, "osctl: boot will try to restore %s\n", DISK_ROOT);
        return -1;
    }
    if (rename(NEXT_ROOT, DISK_ROOT) != 0) {
        dprintf(2, "osctl: cannot activate new root\n");
        if (rename(PREVIOUS_ROOT, DISK_ROOT) != 0)
            dprintf(2, "osctl: restore %s manually from %s\n",
                    DISK_ROOT, PREVIOUS_ROOT);
        (void)remove_tree(NEXT_ROOT, 0);
        return -1;
    }
    if (sync() != 0) {
        dprintf(2, "osctl: new root active, sync failed; old root retained\n");
        return -1;
    }
    if (remove_tree(PREVIOUS_ROOT, 0) != 0 || sync() != 0) {
        dprintf(2, "osctl: new root active, old root cleanup failed\n");
        return -1;
    }
    printf("osctl: installed %s\n", DISK_ROOT);
    return 0;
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
        create_ready(target, id) != 0 || sync() != 0) {
        dprintf(2, "osctl: install incomplete; existing selection unchanged\n");
        if (remove_tree(target, 0) != 0)
            dprintf(2, "osctl: incomplete directory %s needs removal\n", target);
        return -1;
    }
    printf("osctl: installed %s; run 'osctl use %s' to select it\n", id, id);
    return 0;
}

static const char *disk_selection(const release_record_t record[2],
                                  const int valid[2])
{
    int first = valid[1] && (!valid[0] ||
                record[1].generation > record[0].generation) ? 1 : 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        int slot = attempt ? 1 - first : first;
        if (valid[slot] && release_ready(record[slot].id))
            return record[slot].id;
    }
    return "legacy";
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
    release_record_t record[2];
    int valid[2] = {read_record(0, &record[0]) == 0,
                    read_record(1, &record[1]) == 0};
    printf("disk selection: %s\n", disk_selection(record, valid));
    for (unsigned i = 0; i < 2; i++)
        if (valid[i])
            printf("selector %u: %s generation %u %s\n", i,
                   record[i].id, record[i].generation,
                   release_ready(record[i].id) ? "ready" : "incomplete");
    return status_store(RELEASE_STORE, "release");
}

static void list_entry(const char *id, const char *selected,
                       const char *running)
{
    char path[80];
    if (!release_root(id, path)) return;
    printf("%s %s%s\n", strcmp(id, selected) == 0 ? "*" : " ", id,
           running && strcmp(path, running) == 0 ? " (running)" : "");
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
    release_record_t record[2];
    int valid[2] = {read_record(0, &record[0]) == 0,
                    read_record(1, &record[1]) == 0};
    const char *selected = disk_selection(record, valid);
    const char *running = getenv("OS_ROOT");
    printf("available disk releases (* next disk boot):\n");
    list_entry("legacy", selected, running);
    return list_store(RELEASE_STORE, selected, running);
}

static int rollback(void)
{
    release_record_t record[2];
    int valid[2] = {read_record(0, &record[0]) == 0,
                    read_record(1, &record[1]) == 0};
    if (!valid[0] && !valid[1]) return -1;
    if (valid[0] && valid[1])
        return select_release(record[record[0].generation <
                                     record[1].generation ? 0 : 1].id);
    return select_release("legacy");
}

static int remove_tree(const char *path, unsigned depth)
{
    if (depth > COPY_DEPTH_MAX) return -1;
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) return -1;
    stat_t st;
    if (fstat(fd, &st) != 0) { close(fd); return -1; }
    if (S_ISREG(st.mode)) {
        close(fd);
        return unlink(path);
    }
    if (!S_ISDIR(st.mode)) { close(fd); return -1; }
    close(fd);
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
    if (!release_id_valid(id) || strcmp(id, "legacy") == 0) return -1;
    release_record_t record;
    for (unsigned i = 0; i < 2; i++)
        if (read_record(i, &record) == 0 && strcmp(record.id, id) == 0) {
            dprintf(2, "osctl: %s is referenced by a boot selector\n", id);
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
    const char *running = getenv("OS_ROOT");
    if (running && strcmp(running, path) == 0) return -1;
    if (remove_tree(path, 0) != 0 || sync() != 0) return -1;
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
    else if (strcmp(argv[0], "install") == 0 && !argv[1]) result = install();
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
