#ifndef OS_NEWLIB_UNISTD_H
#define OS_NEWLIB_UNISTD_H

#include_next <unistd.h>

/* POSIX confstr names are only enabled by newlib for Cygwin/RTEMS. */
#ifndef _CS_PATH
#define _CS_PATH                                0
#define _CS_POSIX_V7_ILP32_OFF32_CFLAGS         1
#define _CS_POSIX_V7_ILP32_OFF32_LDFLAGS        2
#define _CS_POSIX_V7_ILP32_OFF32_LIBS           3
#define _CS_POSIX_V7_ILP32_OFFBIG_CFLAGS        5
#define _CS_POSIX_V7_ILP32_OFFBIG_LDFLAGS       6
#define _CS_POSIX_V7_ILP32_OFFBIG_LIBS          7
#define _CS_POSIX_V7_LP64_OFF64_CFLAGS          9
#define _CS_POSIX_V7_LP64_OFF64_LDFLAGS        10
#define _CS_POSIX_V7_LP64_OFF64_LIBS           11
#define _CS_POSIX_V7_LPBIG_OFFBIG_CFLAGS       13
#define _CS_POSIX_V7_LPBIG_OFFBIG_LDFLAGS      14
#define _CS_POSIX_V7_LPBIG_OFFBIG_LIBS         15
#define _CS_POSIX_V7_WIDTH_RESTRICTED_ENVS     17
#define _CS_POSIX_V7_THREADS_CFLAGS            18
#define _CS_POSIX_V7_THREADS_LDFLAGS           19
#define _CS_V7_ENV                             20
#define _CS_GNU_LIBC_VERSION                  100
#define _CS_GNU_LIBPTHREAD_VERSION            101
#endif

/* newlib does not declare the legacy absolute break setter. */
int brk(void *addr);
int getentropy(void *buffer, size_t length);
int issetugid(void);
int usleep(useconds_t useconds);
pid_t getpgrp(void);
int setpgid(pid_t pid, pid_t pgid);
pid_t setsid(void);
pid_t getsid(pid_t pid);
pid_t tcgetpgrp(int fd);
int tcsetpgrp(int fd, pid_t pgid);
int chroot(const char *path);
int symlink(const char *target, const char *link_path);
ssize_t readlink(const char *path, char *buf, size_t size);
pid_t waitpid(pid_t pid, int *status, int options);
int execv(const char *path, char *const argv[]);
int execvp(const char *file, char *const argv[]);
char *ttyname(int fd);
int ttyname_r(int fd, char *buf, size_t len);
int gethostname(char *name, size_t len);
int sethostname(const char *name, size_t len);
long pathconf(const char *path, int name);
long fpathconf(int fd, int name);
int access(const char *path, int mode);
uid_t getuid(void);
uid_t geteuid(void);
gid_t getgid(void);
gid_t getegid(void);
int setuid(uid_t uid);
int seteuid(uid_t uid);
int setgid(gid_t gid);
int setegid(gid_t gid);
int setreuid(uid_t ruid, uid_t euid);
int setregid(gid_t rgid, gid_t egid);
int getgroups(int size, gid_t list[]);
int setgroups(int size, const gid_t list[]);
int chown(const char *path, uid_t owner, gid_t group);
int fchown(int fd, uid_t owner, gid_t group);
int lchown(const char *path, uid_t owner, gid_t group);
int fchownat(int dirfd, const char *path, uid_t owner, gid_t group, int flags);
int faccessat(int dirfd, const char *path, int mode, int flags);
int unlinkat(int dirfd, const char *path, int flags);
int linkat(int olddirfd, const char *oldpath,
           int newdirfd, const char *newpath, int flags);
int symlinkat(const char *target, int newdirfd, const char *linkpath);
ssize_t readlinkat(int dirfd, const char *path, char *buf, size_t size);
void sync(void);
int fsync(int fd);

#endif
