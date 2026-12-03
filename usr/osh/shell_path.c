#include "shell_path.h"
#include "sysapi.h"
#include "uconst.h"
#include "uenv.h"
#include "ustring.h"

static const char *shell_root = SHELL_PATH_DEFAULT;
static char config_path[SHELL_PATH_DIR_BYTES] = "/run/os/etc/osh.conf";

void shell_path_init(void)
{
    const char *root = getenv("OS_ROOT");
    if (root && root[0] == '/' && strlen(root) + sizeof("/etc/osh.conf") < sizeof(config_path))
        shell_root = root;
    size_t length = strlen(shell_root);
    memcpy(config_path, shell_root, length);
    memcpy(config_path + length, "/etc/osh.conf", sizeof("/etc/osh.conf"));
}

const char *shell_path_config(void)
{
    return config_path;
}

static size_t path_length(const char *text)
{
    size_t n = 0;
    while (text[n])
        n++;
    return n;
}

static int path_equal(const char *a, const char *b)
{
    size_t i = 0;
    while (a[i] && b[i] && a[i] == b[i])
        i++;
    return a[i] == b[i];
}

static int valid_directory(const char *dir, size_t length)
{
    if (!length || dir[0] != '/')
        return 0;
    for (size_t i = 0; i < length;) {
        while (i < length && dir[i] == '/')
            i++;
        size_t start = i;
        while (i < length && dir[i] != '/')
            i++;
        size_t part = i - start;
        if ((part == 1 && dir[start] == '.') ||
            (part == 2 && dir[start] == '.' && dir[start + 1] == '.'))
            return 0;
    }
    return 1;
}

void shell_path_default(shell_path_t *path)
{
    *path = (shell_path_t){0};
    memcpy(path->dirs[0], "/bin", sizeof("/bin"));
    memcpy(path->dirs[1], "/usr/local/bin", sizeof("/usr/local/bin"));
    path->count = 2;
}

static int parse_dirs(const char *value, size_t length, shell_path_t *path)
{
    size_t start = 0;
    for (size_t i = 0; i <= length; i++) {
        if (i != length && value[i] != ':')
            continue;
        size_t len = i - start;
        const char *entry = value + start;
        int relative_to_root = len && entry[0] == '@' && (len == 1 || entry[1] == '/');
        size_t root_len = relative_to_root ? strlen(shell_root) : 0;
        size_t final_len = relative_to_root ? root_len + len - 1 : len;
        if (path->count == SHELL_PATH_MAX_DIRS || final_len >= SHELL_PATH_DIR_BYTES)
            return -1;
        char *dir = path->dirs[path->count];
        if (relative_to_root) {
            memcpy(dir, shell_root, root_len);
            memcpy(dir + root_len, entry + 1, len - 1);
        } else
            memcpy(dir, entry, len);
        dir[final_len] = 0;
        if (!valid_directory(dir, final_len))
            return -1;
        for (unsigned int j = 0; j < path->count; j++)
            if (path_equal(path->dirs[j], dir))
                return -1;
        path->count++;
        start = i + 1;
    }
    return 0;
}

int shell_path_parse(const char *data, size_t length, shell_path_t *path)
{
    if (!data || !path || length > SHELL_PATH_CONFIG_BYTES)
        return -1;
    shell_path_t parsed = {0};
    int seen = 0;
    for (size_t start = 0; start < length;) {
        size_t end = start;
        while (end < length && data[end] != '\n') {
            if (!data[end])
                return -1;
            end++;
        }
        size_t first = start;
        while (first < end && (data[first] == ' ' || data[first] == '\t'))
            first++;
        size_t last = end;
        if (last > first && data[last - 1] == '\r')
            last--;
        while (last > first && (data[last - 1] == ' ' || data[last - 1] == '\t'))
            last--;
        if (first < last && data[first] != '#') {
            if (seen || last - first < 6 || data[first] != 'P' || data[first + 1] != 'A' ||
                data[first + 2] != 'T' || data[first + 3] != 'H' || data[first + 4] != '=' ||
                parse_dirs(data + first + 5, last - first - 5, &parsed) != 0)
                return -1;
            seen = 1;
        }
        start = end < length ? end + 1 : end;
    }
    if (!seen)
        return -1;
    *path = parsed;
    return 0;
}

int shell_path_load(shell_path_t *path)
{
    if (!path)
        return -1;
    int fd = open(config_path, O_RDONLY, 0);
    if (fd < 0)
        return -1;
    char data[SHELL_PATH_CONFIG_BYTES + 1];
    size_t used = 0;
    int result = -1;
    for (;;) {
        ssize_t n = read(fd, data + used, sizeof(data) - used);
        if (n < 0)
            break;
        if (n == 0) {
            result = shell_path_parse(data, used, path);
            break;
        }
        used += (size_t)n;
        if (used > SHELL_PATH_CONFIG_BYTES)
            break;
    }
    close(fd);
    return result;
}

int shell_path_resolve(const shell_path_t *path, const char *command, char *result,
                       size_t result_size)
{
    if (!path || !command || !*command || !result || !result_size)
        return -1;
    size_t cmd_len = path_length(command);
    if (cmd_len >= USER_PATH_MAX_BYTES || cmd_len >= result_size)
        return -2;
    for (size_t i = 0; i < cmd_len; i++) {
        if (command[i] == '/') {
            for (size_t j = 0; j <= cmd_len; j++)
                result[j] = command[j];
            return 0;
        }
    }
    int too_long = 0;
    for (unsigned int i = 0; i < path->count; i++) {
        size_t dir_len = path_length(path->dirs[i]);
        int slash = dir_len && path->dirs[i][dir_len - 1] != '/';
        size_t length = dir_len + slash + cmd_len;
        if (length >= USER_PATH_MAX_BYTES || length >= result_size) {
            too_long = 1;
            continue;
        }
        size_t pos = 0;
        for (size_t j = 0; j < dir_len; j++)
            result[pos++] = path->dirs[i][j];
        if (slash)
            result[pos++] = '/';
        for (size_t j = 0; j < cmd_len; j++)
            result[pos++] = command[j];
        result[pos] = 0;
        int fd = open(result, O_RDONLY, 0);
        if (fd < 0)
            continue;
        stat_t st;
        int regular = fstat(fd, &st) == 0 && S_ISREG(st.mode);
        close(fd);
        if (regular)
            return 0;
    }
    return too_long ? -2 : -1;
}
