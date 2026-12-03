/* Single-account authorized_keys adapter.  The existing OS has no Unix
 * UID/permission model: every local program is trusted with /root.  SSH
 * authentication still requires an exact, signed Ed25519 public key. */
#include "sysapi.h"
#include "uconst.h"
#include "ustring.h"
#include "vendor/tinyssh/subprocess.h"

#ifndef SSH_AUTH_KEYS
#define SSH_AUTH_KEYS "/etc/ssh/authorized_keys"
#endif
#define SSH_KEY_LINE_MAX 1024

static int line_matches(const char *line, size_t length, const char *algorithm, const char *key)
{
    size_t alen = strlen(algorithm), klen = strlen(key);
    if (length < alen + 1 + klen)
        return 0;
    if (memcmp(line, algorithm, alen) != 0 || line[alen] != ' ')
        return 0;
    if (memcmp(line + alen + 1, key, klen) != 0)
        return 0;
    size_t end = alen + 1 + klen;
    return end == length || line[end] == ' ' || line[end] == '\t';
}

int subprocess_auth(const char *account, const char *algorithm, const char *key)
{
    if (!account || !algorithm || !key || strcmp(account, "root") != 0 ||
        strcmp(algorithm, "ssh-ed25519") != 0)
        return -1;

    int fd = open(SSH_AUTH_KEYS, O_RDONLY | O_NOFOLLOW, 0);
    if (fd < 0)
        return -1;
    stat_t st;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.mode)) {
        close(fd);
        return -1;
    }
    char line[SSH_KEY_LINE_MAX];
    size_t used = 0;
    int overlong = 0;
    int result = -1;
    for (;;) {
        char ch;
        ssize_t n = read(fd, &ch, 1);
        if (n < 0)
            break;
        if (n == 0 || ch == '\n') {
            if (!overlong && used && line_matches(line, used, algorithm, key)) {
                result = 0;
                break;
            }
            if (n == 0)
                break;
            used = 0;
            overlong = 0;
        } else if (used < sizeof line) {
            line[used++] = ch;
        } else {
            overlong = 1;
        }
    }
    close(fd);
    return result;
}
