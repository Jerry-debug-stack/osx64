#ifndef OS_USER_SIGNAL_H
#define OS_USER_SIGNAL_H

#include <stdint.h>

/* A deliberately small signal ABI.  Numbers match the familiar Unix names. */
#define SIGINT  2
#define SIGKILL 9
#define SIGTERM 15
#define SIG_DFL ((void (*)(int))0)
#define SIG_IGN ((void (*)(int))1)

typedef void (*signal_handler_t)(int);
#define SIG_ERR ((signal_handler_t)(uintptr_t)-1)

signal_handler_t signal(int signum, signal_handler_t handler);
int kill(int pid, int signum);
int getpid(void);
int getppid(void);
int getpgrp(void);
int setpgid(int pid, int pgid);
int tcgetpgrp(int fd);
int tcsetpgrp(int fd, int pgid);

#endif
