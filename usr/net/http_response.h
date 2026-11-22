#ifndef HTTP_RESPONSE_H
#define HTTP_RESPONSE_H

/* Consumes and closes the connected TCP fd. Publishes path only on success. */
int http_save_response(int fd, const char *path);

#endif
