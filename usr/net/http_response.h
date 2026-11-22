#ifndef HTTP_RESPONSE_H
#define HTTP_RESPONSE_H

#include <stddef.h>

typedef int (*http_receive_fn)(void *context, void *buffer, size_t size);
typedef int (*http_finish_fn)(void *context);

/* Consumes the stream and finishes it before publishing path. */
int http_save_response_stream(void *context, http_receive_fn receive,
                              http_finish_fn finish, const char *program,
                              const char *path);
/* Consumes and closes the connected TCP fd. Publishes path only on success. */
int http_save_response(int fd, const char *path);

#endif
