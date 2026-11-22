#ifndef OS_USER_SIGNAL_H
#define OS_USER_SIGNAL_H

#include <stdint.h>

/* Standard signal numbers used by newlib's generic x86_64 target. */
#define SIGHUP   1
#define SIGINT   2
#define SIGQUIT  3
#define SIGILL   4
#define SIGTRAP  5
#define SIGABRT  6
#define SIGIOT   6
#define SIGEMT   7
#define SIGFPE   8
#define SIGKILL  9
#define SIGBUS  10
#define SIGSEGV 11
#define SIGSYS  12
#define SIGPIPE 13
#define SIGALRM 14
#define SIGTERM 15
#define SIGURG  16
#define SIGSTOP 17
#define SIGTSTP 18
#define SIGCONT 19
#define SIGCHLD 20
#define SIGTTIN 21
#define SIGTTOU 22
#define SIGIO   23
#define SIGPOLL SIGIO
#define SIGXCPU 24
#define SIGXFSZ 25
#define SIGVTALRM 26
#define SIGPROF 27
#define SIGWINCH 28
#define SIGLOST 29
#define SIGUSR1 30
#define SIGUSR2 31
#define SIG_BLOCK 1
#define SIG_UNBLOCK 2
#define SIG_SETMASK 0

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
