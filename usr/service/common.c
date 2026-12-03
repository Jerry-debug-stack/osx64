#include "service.h"
#include "sysapi.h"
#include "uconst.h"
#include "ustring.h"
#include "uprintf.h"
#include "usignal.h"

static unsigned request_serial;

int svc_write_all(int fd, const void *bytes, size_t count)
{
    const char *p = bytes;
    while (count) {
        ssize_t n = write(fd, p, count);
        if (n <= 0)
            return n < 0 ? (int)n : OS_ERR_IO;
        if ((size_t)n > count)
            return OS_ERR_BAD_FORMAT;
        p += n;
        count -= (size_t)n;
    }
    return 0;
}

int svc_read_file(const char *path, char *out, size_t capacity)
{
    if (!capacity)
        return OS_ERR_INVALID;
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0)
        return fd;
    size_t used = 0;
    while (used < capacity - 1) {
        ssize_t n = read(fd, out + used, capacity - 1 - used);
        if (n < 0) {
            close(fd);
            return (int)n;
        }
        if (!n)
            break;
        used += (size_t)n;
    }
    char extra;
    ssize_t extra_result = read(fd, &extra, 1);
    int close_result = close(fd);
    if (extra_result < 0)
        return (int)extra_result;
    if (extra_result != 0)
        return OS_ERR_TRUNCATED;
    if (close_result < 0)
        return close_result;
    out[used] = 0;
    return (int)used;
}

int svc_is_directory(const char *path)
{
    int fd = open(path, O_RDONLY | O_DIRECTORY, 0);
    if (fd < 0)
        return 0;
    close(fd);
    return 1;
}

int svc_mkdir(const char *path)
{
    if (svc_is_directory(path))
        return 0;
    return mkdir(path, 0755);
}

int svc_name_valid(const char *name)
{
    size_t length = strlen(name);
    if (!length || length > 32)
        return 0;
    for (size_t i = 0; i < length; i++) {
        char c = name[i];
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')
            continue;
        return 0;
    }
    return 1;
}

int svc_id_valid(const char *id)
{
    if (strncmp(id, "system:", 7) == 0)
        return svc_name_valid(id + 7);
    if (strncmp(id, "user:", 5) == 0)
        return svc_name_valid(id + 5);
    return 0;
}

int svc_request(const char *verb, const char *arg, char *reply, size_t capacity)
{
    if (!verb || !arg || !reply || capacity < 16)
        return OS_ERR_INVALID;
    reply[0] = 0;
    char session[48];
    int length = svc_read_file(SVC_SESSION, session, sizeof(session));
    if (length == OS_ERR_NOT_FOUND)
        return OS_ERR_UNAVAILABLE;
    if (length < 0)
        return length;
    if (length < 2 || session[length - 1] != '\n')
        return OS_ERR_BAD_FORMAT;
    session[length - 1] = 0;
    for (int i = 0; session[i]; i++)
        if (!((session[i] >= '0' && session[i] <= '9') || (session[i] >= 'a' && session[i] <= 'f')))
            return OS_ERR_BAD_FORMAT;

    char name[100], request[150], temporary[160], response[160];
    u_format(name, sizeof(name), "%s-%u-%u-%u", session, (unsigned)getpid(), (uint32_t)time(),
             ++request_serial);
    u_format(request, sizeof(request), "%s/%s", SVC_REQUESTS, name);
    u_format(temporary, sizeof(temporary), "%s/.%s", SVC_REQUESTS, name);
    u_format(response, sizeof(response), "%s/%s", SVC_RESPONSES, name);
    char body[256];
    int bytes = u_format(body, sizeof(body), "%s %s\n", verb, arg);
    if (bytes <= 0 || bytes >= (int)sizeof(body) - 1)
        return OS_ERR_TOO_LARGE;
    int fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0)
        return fd;
    int result = svc_write_all(fd, body, bytes);
    int close_result = close(fd);
    if (!result && close_result < 0)
        result = close_result;
    if (!result)
        result = rename(temporary, request);
    if (result) {
        unlink(temporary);
        return result;
    }

    /* Shutdown can wait for a service's 60 s stop deadline and one final
     * reap; ordinary control requests retain the 10 s bound. */
    unsigned attempts = !strcmp(verb, "shutdown") ? 1400 : 200;
    for (unsigned i = 0; i < attempts; i++) {
        int n = svc_read_file(response, reply, capacity);
        if (n >= 3) {
            unlink(response);
            if (strncmp(reply, "OK\n", 3) == 0) {
                memmove(reply, reply + 3, n - 2);
                return 0;
            }
            if (n >= 4 && strncmp(reply, "ERR\n", 4) == 0) {
                memmove(reply, reply + 4, n - 3);
                return OS_ERR_SERVICE_FAILED;
            }
            strcpy(reply, "malformed response\n");
            return OS_ERR_BAD_FORMAT;
        }
        if (n >= 0 || n == OS_ERR_TRUNCATED) {
            unlink(response);
            strcpy(reply, "malformed response\n");
            return OS_ERR_BAD_FORMAT;
        }
        if (sleep_ms(50) < 0) {
            strcpy(reply, "request interrupted\n");
            return OS_ERR_INTERRUPTED;
        }
    }
    strcpy(reply, "manager did not respond\n");
    return OS_ERR_TIMEOUT;
}
