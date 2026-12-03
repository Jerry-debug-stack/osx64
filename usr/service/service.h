#ifndef OSX64_SERVICE_H
#define OSX64_SERVICE_H

#include <stddef.h>

#define SVC_RUN "/run/serviced"
#define SVC_REQUESTS SVC_RUN "/requests"
#define SVC_RESPONSES SVC_RUN "/responses"
#define SVC_READY SVC_RUN "/ready"
#define SVC_SESSION SVC_RUN "/session"
#define SVC_STOPPED SVC_RUN "/stopped"
#define SVC_LOCAL "/etc/services"
#define SVC_LOG_DIR "/var/log/service-manager"
#define SVC_UNIT_LOG_DIR "/var/log/services"

/* Public service configuration limits. manager.conf may contain MaxUnits=N;
 * an absent or invalid file uses the default. Unit files may override the
 * two deadlines with positive decimal milliseconds. Values outside the
 * ranges below reject that unit, not the entire manager. */
#define SVC_MAX_UNITS 1024U
#define SVC_DEFAULT_UNITS 256U
#define SVC_START_TIMEOUT_DEFAULT_MS 12000U
#define SVC_START_TIMEOUT_MAX_MS 1000000U
#define SVC_STOP_TIMEOUT_DEFAULT_MS 3000U
#define SVC_STOP_TIMEOUT_MAX_MS 60000U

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
