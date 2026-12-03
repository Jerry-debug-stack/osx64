#include "sysapi.h"
#include "uconst.h"
#include "mem.h"
#include "uprintf.h"
#include "dirent_iter.h"
#include "ustring.h"

/* Paths passed to syscalls are bounded by USER_PATH_MAX_BYTES. Normalize
 * components before comparing paths or recursing into a copied directory. */
static int append_components(char *out, size_t *used, const char *input)
{
    while (*input) {
        while (*input == '/')
            input++;
        if (!*input)
            break;
        const char *start = input;
        while (*input && *input != '/')
            input++;
        size_t len = (size_t)(input - start);
        if (len == 1 && start[0] == '.')
            continue;
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            while (*used > 1 && out[*used - 1] != '/')
                (*used)--;
            if (*used > 1)
                (*used)--;
            out[*used] = 0;
            continue;
        }
        size_t slash = *used > 1;
        if (*used + slash >= USER_PATH_MAX_BYTES || len >= USER_PATH_MAX_BYTES - *used - slash)
            return -1;
        if (slash)
            out[(*used)++] = '/';
        memcpy(out + *used, start, len);
        *used += len;
        out[*used] = 0;
    }
    return 0;
}

static char *absolute_path(const char *input)
{
    if (!input || !*input)
        return NULL;
    char *out = malloc(USER_PATH_MAX_BYTES);
    if (!out)
        return NULL;
    size_t used = 1;
    out[0] = '/';
    out[1] = 0;
    if (input[0] != '/') {
        char *cwd = malloc(USER_PATH_MAX_BYTES);
        if (!cwd) {
            free(out);
            return NULL;
        }
        int ok = getcwd(cwd, USER_PATH_MAX_BYTES) >= 0 && append_components(out, &used, cwd) == 0;
        free(cwd);
        if (!ok) {
            free(out);
            return NULL;
        }
    }
    if (append_components(out, &used, input) != 0) {
        free(out);
        return NULL;
    }
    return out;
}

static char *join_path(const char *parent, const char *name)
{
    size_t parent_len = strlen(parent);
    size_t name_len = strlen(name);
    size_t slash = parent_len > 1;
    if (!name_len || parent_len + slash >= USER_PATH_MAX_BYTES ||
        name_len >= USER_PATH_MAX_BYTES - parent_len - slash)
        return NULL;
    char *joined = malloc(parent_len + slash + name_len + 1);
    if (!joined)
        return NULL;
    memcpy(joined, parent, parent_len);
    if (slash)
        joined[parent_len] = '/';
    memcpy(joined + parent_len + slash, name, name_len);
    joined[parent_len + slash + name_len] = 0;
    return joined;
}

static const char *last_component(const char *path)
{
    const char *last = path;
    for (const char *p = path; *p; p++)
        if (*p == '/')
            last = p + 1;
    return last;
}

static int is_within(const char *parent, const char *path)
{
    size_t len = strlen(parent);
    if (strcmp(parent, path) == 0)
        return 1;
    if (len == 1 && parent[0] == '/')
        return path[0] == '/';
    return strncmp(parent, path, len) == 0 && path[len] == '/';
}

static int valid_entry_name(const dirent_t *dir, size_t capacity)
{
    size_t header = offsetof(dirent_t, d_name);
    if (dir->d_reclen <= header || dir->d_reclen > capacity)
        return 0;
    size_t limit = dir->d_reclen - header;
    for (size_t i = 0; i < limit; i++) {
        if (dir->d_name[i] == 0)
            return i > 0;
        if (dir->d_name[i] == '/')
            return 0;
    }
    return 0;
}

static int copy_file(const char *src, const char *dst)
{
    int src_fd = open(src, O_RDONLY, 0);
    if (src_fd < 0) {
        dprintf(2, "cp: cannot open '%s'\n", src);
        return -1;
    }
    /* Do not truncate on open: src and dst may be the same inode, including
     * through hard links. Sequential reads and writes at matching offsets
     * leave that inode intact; only trim any excess after the copy finishes. */
    int dst_fd = open(dst, O_WRONLY | O_CREAT, 0644);
    if (dst_fd < 0) {
        dprintf(2, "cp: cannot create '%s'\n", dst);
        close(src_fd);
        return -1;
    }
    stat_t dst_stat;
    if (fstat(dst_fd, &dst_stat) != 0 || !S_ISREG(dst_stat.mode)) {
        printf("cp: target '%s' is not a regular file\n", dst);
        close(src_fd);
        close(dst_fd);
        return -1;
    }

    char buf[4096];
    off_t copied = 0;
    for (;;) {
        ssize_t n = read(src_fd, buf, sizeof(buf));
        if (n < 0) {
            dprintf(2, "cp: read error\n");
            close(src_fd);
            close(dst_fd);
            return -1;
        }
        if (n == 0)
            break;
        for (ssize_t done = 0; done < n;) {
            ssize_t written = write(dst_fd, buf + done, (size_t)(n - done));
            if (written <= 0) {
                dprintf(2, "cp: write error\n");
                close(src_fd);
                close(dst_fd);
                return -1;
            }
            done += written;
        }
        copied += n;
    }
    if (ftruncate(dst_fd, copied) != 0) {
        dprintf(2, "cp: truncate error\n");
        close(src_fd);
        close(dst_fd);
        return -1;
    }
    close(src_fd);
    close(dst_fd);
    printf("cp: copied '%s' to '%s'\n", src, dst);
    return 0;
}

static int copy_entry(const char *src, const char *dst)
{
    int src_fd = open(src, O_RDONLY, 0);
    if (src_fd < 0) {
        dprintf(2, "cp: cannot open '%s'\n", src);
        return -1;
    }
    stat_t src_stat;
    if (fstat(src_fd, &src_stat) != 0) {
        dprintf(2, "cp: cannot stat '%s'\n", src);
        close(src_fd);
        return -1;
    }
    if (S_ISREG(src_stat.mode)) {
        close(src_fd);
        int dst_fd = open(dst, O_RDONLY, 0);
        int is_dir = 0;
        if (dst_fd >= 0) {
            stat_t dst_stat;
            is_dir = fstat(dst_fd, &dst_stat) == 0 && S_ISDIR(dst_stat.mode);
            close(dst_fd);
        }
        if (!is_dir)
            return copy_file(src, dst);
        char *file_dst = join_path(dst, last_component(src));
        if (!file_dst) {
            printf("cp: destination path too long\n");
            return -1;
        }
        int result = copy_file(src, file_dst);
        free(file_dst);
        return result;
    }
    if (!S_ISDIR(src_stat.mode)) {
        printf("cp: '%s' is not a regular file or directory\n", src);
        close(src_fd);
        return -1;
    }
    if (is_within(src, dst)) {
        printf("cp: destination is inside source directory\n");
        close(src_fd);
        return -1;
    }
    int dst_fd = open(dst, O_RDONLY, 0);
    if (dst_fd >= 0) {
        dprintf(2, "cp: target '%s' already exists (cannot overwrite directory)\n", dst);
        close(dst_fd);
        close(src_fd);
        return -1;
    }
    if (mkdir(dst, 0755) < 0) {
        dprintf(2, "cp: cannot create directory '%s'\n", dst);
        close(src_fd);
        return -1;
    }

    dirent_iter_t dir_iter;
    dirent_iter_init(&dir_iter, src_fd);
    dirent_t *dir;
    while ((dir = dirent_iter_next(&dir_iter)) != NULL) {
        if (!valid_entry_name(dir, dir->d_reclen)) {
            dprintf(2, "cp: invalid directory entry\n");
            close(src_fd);
            return -1;
        }
        if (strcmp(dir->d_name, ".") == 0 || strcmp(dir->d_name, "..") == 0)
            continue;
        char *child_src = join_path(src, dir->d_name);
        char *child_dst = join_path(dst, dir->d_name);
        if (!child_src || !child_dst) {
            printf("cp: child path too long\n");
            free(child_src);
            free(child_dst);
            close(src_fd);
            return -1;
        }
        int result = copy_entry(child_src, child_dst);
        free(child_src);
        free(child_dst);
        if (result != 0) {
            close(src_fd);
            return -1;
        }
    }
    if (dir_iter.error < 0) {
        dprintf(2, "cp: cannot read directory '%s' (%d)\n", src, dir_iter.error);
        close(src_fd);
        return -1;
    }
    close(src_fd);
    printf("cp: copied directory '%s' to '%s'\n", src, dst);
    return 0;
}

int main(char *argv[])
{
    if (!argv || !argv[0] || !argv[1] || argv[2]) {
        printf("cp [source] [destination]\nCopy file or directory recursively.\n");
        exit(1);
    }
    char *src = absolute_path(argv[0]);
    char *dst = absolute_path(argv[1]);
    if (!src || !dst) {
        dprintf(2, "cp: path too long or invalid\n");
        free(src);
        free(dst);
        exit(1);
    }
    int result = copy_entry(src, dst);
    free(src);
    free(dst);
    exit(result == 0 ? 0 : 1);
}
