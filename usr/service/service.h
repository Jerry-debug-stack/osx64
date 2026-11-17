#ifndef OSX64_SERVICE_H
#define OSX64_SERVICE_H

#include <stddef.h>

#define SVC_RUN "/run/serviced"
#define SVC_REQUESTS SVC_RUN "/requests"
#define SVC_RESPONSES SVC_RUN "/responses"
#define SVC_READY SVC_RUN "/ready"
#define SVC_SESSION SVC_RUN "/session"
#define SVC_STOPPED SVC_RUN "/stopped"
#define SVC_LOCAL "/root/etc/services"
#define SVC_LOG_DIR "/root/var/log/service-manager"

int svc_write_all(int fd, const void *bytes, size_t count);
int svc_read_file(const char *path, char *out, size_t capacity);
int svc_is_directory(const char *path);
int svc_mkdir(const char *path);
int svc_name_valid(const char *name);
int svc_id_valid(const char *id);
/* 0: accepted; negative OS_ERR_* on manager or transport failure.
 * A manager rejection leaves its explanation in reply. */
int svc_request(const char *verb, const char *arg, char *reply,
                size_t capacity);

#endif
