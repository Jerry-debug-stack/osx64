#include "network_control.h"
#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"
#include "ustring.h"
#include "usignal.h"

static unsigned serial;

int net_request_submit(net_request_t *request)
{
    if (!request) return OS_ERR_INVALID;
    char session[40], name[100], pending[150], path[150], reply[150];
    int fd = open(NET_SESSION_FILE, O_RDONLY, 0);
    if (fd < 0) return OS_ERR_UNAVAILABLE;
    ssize_t n = read(fd, session, sizeof(session) - 1);
    int closed = close(fd);
    if (n <= 1 || n >= (ssize_t)sizeof(session) || closed < 0 ||
        session[n - 1] != '\n') return OS_ERR_BAD_FORMAT;
    session[n - 1] = 0;
    for (int i = 0; session[i]; i++)
        if (!((session[i] >= '0' && session[i] <= '9') ||
              (session[i] >= 'a' && session[i] <= 'f')))
            return OS_ERR_BAD_FORMAT;
    int pid = getpid();
    if (u_format(name, sizeof(name), "%s-%d-%u-%u", session, pid,
                 (unsigned)time(), ++serial) >= sizeof(name) ||
        u_format(pending, sizeof(pending), "%s/.%s", NET_REQUESTS_DIR,
                 name) >= sizeof(pending) ||
        u_format(path, sizeof(path), "%s/%s", NET_REQUESTS_DIR,
                 name) >= sizeof(path) ||
        u_format(reply, sizeof(reply), "%s/%s", NET_RESPONSES_DIR,
                 name) >= sizeof(reply)) return OS_ERR_TOO_LARGE;
    request->magic = NET_CONTROL_MAGIC;
    request->sender_pid = pid;
    fd = open(pending, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return fd;
    ssize_t written = write(fd, (const char *)request, sizeof(*request));
    closed = close(fd);
    if (written != sizeof(*request) || closed < 0 ||
        rename(pending, path) != 0) {
        unlink(pending);
        return OS_ERR_IO;
    }
    for (unsigned attempt = 0; attempt < 200; attempt++) {
        int response = 0;
        fd = open(reply, O_RDONLY, 0);
        if (fd >= 0) {
            n = read(fd, (char *)&response, sizeof(response));
            closed = close(fd);
            unlink(reply);
            return n == sizeof(response) && closed == 0 ?
                   response : OS_ERR_BAD_FORMAT;
        }
        if (sleep_ms(50) < 0) {
            unlink(path);
            unlink(reply);
            return OS_ERR_INTERRUPTED;
        }
    }
    unlink(path);
    unlink(reply);
    return OS_ERR_TIMEOUT;
}
