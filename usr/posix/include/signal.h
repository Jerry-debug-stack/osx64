#ifndef OS_POSIX_SIGNAL_H
#define OS_POSIX_SIGNAL_H

#include <sys/types.h>
#include <stdint.h>
#define SIGINT 2
#define SIGKILL 9
#define SIGTERM 15
#define SIG_DFL ((void (*)(int))0)
#define SIG_IGN ((void (*)(int))1)
typedef void (*sighandler_t)(int);
#define SIG_ERR ((sighandler_t)(uintptr_t)-1)
sighandler_t signal(int signum, sighandler_t handler);
int kill(pid_t pid, int signal);

#endif
