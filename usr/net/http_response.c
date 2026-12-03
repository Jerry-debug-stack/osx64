#include "http_response.h"
#include "sysapi.h"
#include "uconst.h"
#include "uio.h"
#include "uerror.h"
#include "uprintf.h"
#include "ustring.h"
#include "mem.h"

#define HTTP_HEADER_MAX 8192
#define HTTP_LINE_MAX 256

typedef struct http_body {
    int file;
    uint64_t written;
    uint64_t content_length;
    int has_length;
    int chunked;
    int done;
    int chunk_state;
    uint64_t remaining;
    char line[HTTP_LINE_MAX];
    unsigned line_used;
} http_body_t;

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

static int name_is(const char *name, size_t size, const char *expected)
{
    size_t i = 0;
    for (; i < size && expected[i]; i++)
        if (lower(name[i]) != expected[i])
            return 0;
    return i == size && !expected[i];
}

static int decimal64(const char *text, size_t size, uint64_t *value)
{
    uint64_t number = 0;
    if (!size)
        return -1;
    for (size_t i = 0; i < size; i++) {
        if (text[i] < '0' || text[i] > '9')
            return -1;
        unsigned digit = text[i] - '0';
        if (number > (UINT64_MAX - digit) / 10)
            return -1;
        number = number * 10 + digit;
    }
    *value = number;
    return 0;
}

static size_t crlf_at(const char *text, size_t size, size_t from)
{
    for (size_t i = from; i + 1 < size; i++)
        if (text[i] == '\r' && text[i + 1] == '\n')
            return i;
    return size;
}

static int parse_headers(const char *text, size_t size, http_body_t *body, const char *program)
{
    size_t end = crlf_at(text, size, 0);
    if (end == size || end < 12 || text[0] != 'H' || text[1] != 'T' || text[2] != 'T' ||
        text[3] != 'P' || text[4] != '/' || text[5] != '1' || text[6] != '.' ||
        (text[7] != '0' && text[7] != '1') || text[8] != ' ' || text[9] < '0' || text[9] > '9' ||
        text[10] < '0' || text[10] > '9' || text[11] < '0' || text[11] > '9')
        return OS_ERR_BAD_FORMAT;
    int status = (text[9] - '0') * 100 + (text[10] - '0') * 10 + text[11] - '0';
    char location[HTTP_LINE_MAX] = {0};
    int transfer_encoding = 0;
    for (size_t at = end + 2; at < size;) {
        end = crlf_at(text, size, at);
        if (end == size)
            return OS_ERR_BAD_FORMAT;
        if (end == at)
            break;
        size_t colon = at;
        while (colon < end && text[colon] != ':')
            colon++;
        if (colon == end)
            return OS_ERR_BAD_FORMAT;
        size_t value = colon + 1;
        while (value < end && (text[value] == ' ' || text[value] == '\t'))
            value++;
        size_t value_end = end;
        while (value_end > value && (text[value_end - 1] == ' ' || text[value_end - 1] == '\t'))
            value_end--;
        if (name_is(text + at, colon - at, "content-length")) {
            uint64_t length;
            if (decimal64(text + value, value_end - value, &length) ||
                (body->has_length && body->content_length != length))
                return OS_ERR_BAD_FORMAT;
            body->has_length = 1;
            body->content_length = length;
        } else if (name_is(text + at, colon - at, "transfer-encoding")) {
            transfer_encoding++;
            if (transfer_encoding != 1 || !name_is(text + value, value_end - value, "chunked"))
                return OS_ERR_BAD_FORMAT;
            body->chunked = 1;
        } else if (name_is(text + at, colon - at, "location") &&
                   value_end - value < sizeof(location)) {
            memcpy(location, text + value, value_end - value);
            location[value_end - value] = 0;
        }
        at = end + 2;
    }
    if (body->chunked && (body->has_length || text[7] == '0'))
        return OS_ERR_BAD_FORMAT;
    /* A partial-content response is not a complete downloadable resource. */
    if (status != 200 && status != 204) {
        if (status >= 300 && status < 400 && location[0])
            dprintf(2, "%s: redirect (%d) to %s; not followed\n", program, status, location);
        else
            dprintf(2, "%s: HTTP status %d\n", program, status);
        return OS_ERR_REMOTE_REJECTED;
    }
    if (status == 204 || status == 205)
        body->done = 1;
    if (body->has_length && !body->content_length)
        body->done = 1;
    return 0;
}

static int write_body(http_body_t *body, const char *data, size_t size)
{
    if (UINT64_MAX - body->written < size)
        return OS_ERR_TOO_LARGE;
    ssize_t written = u_write_all(body->file, data, size);
    if (written < 0)
        return (int)written;
    if (written != (ssize_t)size)
        return OS_ERR_IO;
    body->written += size;
    return 0;
}

/* The chunk parser consumes arbitrary TCP splits, including CRLF split
 * across recv calls. Trailers are ignored but must end with an empty line. */
static int feed_chunked(http_body_t *body, const char *data, size_t size)
{
    size_t at = 0;
    while (at < size && !body->done) {
        if (body->chunk_state == 1) {
            size_t bytes = size - at;
            if (bytes > body->remaining)
                bytes = (size_t)body->remaining;
            int result = write_body(body, data + at, bytes);
            if (result < 0)
                return result;
            at += bytes;
            body->remaining -= bytes;
            if (!body->remaining)
                body->chunk_state = 2;
            continue;
        }
        char ch = data[at++];
        if (body->chunk_state == 2 || body->chunk_state == 3) {
            if (ch != (body->chunk_state == 2 ? '\r' : '\n'))
                return OS_ERR_BAD_FORMAT;
            body->chunk_state = body->chunk_state == 2 ? 3 : 0;
            continue;
        }
        if (ch == '\n') {
            if (!body->line_used || body->line[body->line_used - 1] != '\r')
                return OS_ERR_BAD_FORMAT;
            body->line_used--;
            if (body->chunk_state == 4) {
                if (!body->line_used)
                    body->done = 1;
            } else {
                uint64_t length = 0;
                unsigned digits = 0;
                for (unsigned i = 0; i < body->line_used; i++) {
                    char c = lower(body->line[i]);
                    if (c == ';')
                        break;
                    unsigned digit = c >= '0' && c <= '9'   ? c - '0'
                                     : c >= 'a' && c <= 'f' ? c - 'a' + 10
                                                            : 16;
                    if (digit == 16 || length > (UINT64_MAX - digit) / 16)
                        return OS_ERR_BAD_FORMAT;
                    length = length * 16 + digit;
                    digits++;
                }
                if (!digits)
                    return OS_ERR_BAD_FORMAT;
                body->remaining = length;
                body->chunk_state = length ? 1 : 4;
            }
            body->line_used = 0;
        } else {
            if (body->line_used >= sizeof(body->line) - 1)
                return OS_ERR_TOO_LARGE;
            body->line[body->line_used++] = ch;
        }
    }
    return body->done && at < size ? OS_ERR_BAD_FORMAT : 0;
}

static int feed_body(http_body_t *body, const char *data, size_t size)
{
    if (body->done)
        return size ? OS_ERR_BAD_FORMAT : 0;
    if (body->chunked)
        return feed_chunked(body, data, size);
    if (body->has_length && size > body->content_length - body->written)
        return OS_ERR_BAD_FORMAT;
    int result = write_body(body, data, size);
    if (result < 0)
        return result;
    if (body->has_length && body->written == body->content_length)
        body->done = 1;
    return 0;
}

int http_save_response_stream(void *context, http_receive_fn receive, http_finish_fn finish,
                              const char *program, const char *path)
{
    int status = OS_ERR_UNCLASSIFIED;
    int temp_created = 0;
    int published = 0;
    char *headers = malloc(HTTP_HEADER_MAX);
    char *temporary = NULL;
    http_body_t body = {.file = -1};
    size_t used = 0, header_end = 0;
    if (!headers) {
        status = OS_ERR_NO_MEMORY;
        goto out;
    }
    while (!header_end) {
        if (used == HTTP_HEADER_MAX) {
            status = OS_ERR_TOO_LARGE;
            goto out;
        }
        size_t capacity = HTTP_HEADER_MAX - used;
        if (capacity > TCP_RECV_MAX)
            capacity = TCP_RECV_MAX;
        int got = receive(context, headers + used, capacity);
        if (got <= 0) {
            status = got < 0 ? got : OS_ERR_TRUNCATED;
            goto out;
        }
        used += got;
        for (size_t i = 3; i < used; i++)
            if (headers[i - 3] == '\r' && headers[i - 2] == '\n' && headers[i - 1] == '\r' &&
                headers[i] == '\n') {
                header_end = i + 1;
                break;
            }
    }
    status = parse_headers(headers, header_end, &body, program);
    if (status < 0)
        goto out;
    size_t path_len = strlen(path);
    if (!path_len || path_len + 32 >= USER_PATH_MAX_BYTES) {
        status = !path_len ? OS_ERR_INVALID : OS_ERR_TOO_LARGE;
        goto out;
    }
    int existing = open(path, O_RDONLY, 0);
    if (existing >= 0) {
        close(existing);
        dprintf(2, "%s: destination already exists\n", program);
        status = OS_ERR_EXISTS;
        goto out;
    }
    if (existing != OS_ERR_NOT_FOUND) {
        status = existing;
        goto out;
    }
    temporary = malloc(path_len + 32);
    if (!temporary) {
        status = OS_ERR_NO_MEMORY;
        goto out;
    }
    memcpy(temporary, path, path_len);
    u_format(temporary + path_len, 32, ".http.%u", (uint32_t)time());
    body.file = open(temporary, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (body.file < 0) {
        status = body.file;
        goto out;
    }
    temp_created = 1;
    status = feed_body(&body, headers + header_end, used - header_end);
    if (status < 0)
        goto out;
    while (!body.done) {
        char chunk[1024];
        int got = receive(context, chunk, sizeof(chunk));
        if (got < 0) {
            status = got;
            goto out;
        }
        if (!got) {
            if (body.chunked || body.has_length) {
                status = OS_ERR_TRUNCATED;
                goto out;
            }
            body.done = 1;
            break;
        }
        status = feed_body(&body, chunk, got);
        if (status < 0)
            goto out;
    }
    status = finish(context);
    if (status < 0)
        goto out;
    status = close(body.file);
    if (status < 0) {
        body.file = -1;
        goto out;
    }
    body.file = -1;
    status = sync();
    if (status < 0)
        goto out;
    status = rename(temporary, path);
    if (status < 0)
        goto out;
    published = 1;
    status = sync();
    if (status < 0)
        goto out;
    printf("%s: saved %lu bytes to %s\n", program, body.written, path);
out:
    if (body.file >= 0)
        close(body.file);
    if (status && temp_created && !published)
        unlink(temporary);
    if (status)
        dprintf(2,
                published ? "%s: saved file, but final sync failed (%d)\n"
                          : "%s: download failed; destination unchanged (%d)\n",
                program, status);
    free(temporary);
    free(headers);
    return status;
}

static int tcp_receive(void *context, void *buffer, size_t size)
{
    return tcp_recv(*(int *)context, buffer, size, 8000);
}

static int tcp_finish(void *context)
{
    int *fd = context;
    int result = tcp_close(*fd, 3000);
    if (!result)
        *fd = -1;
    return result;
}

int http_save_response(int fd, const char *path)
{
    int result = http_save_response_stream(&fd, tcp_receive, tcp_finish, "httpget", path);
    if (fd >= 0)
        close(fd);
    return result;
}
