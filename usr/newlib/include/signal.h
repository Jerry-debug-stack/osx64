#ifndef OS_NEWLIB_SIGNAL_H
#define OS_NEWLIB_SIGNAL_H

#include_next <signal.h>

#ifndef OS_NEWLIB_STRUCT_SIGACTION
#define OS_NEWLIB_STRUCT_SIGACTION
struct sigaction {
    void (*sa_handler)(int);
    unsigned long sa_mask;
    int sa_flags;
};
#endif

int sigaction(int sig, const struct sigaction *act, struct sigaction *oldact);

#endif
