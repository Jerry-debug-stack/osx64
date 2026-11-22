#ifndef OS_NEWLIB_UNISTD_H
#define OS_NEWLIB_UNISTD_H

#include_next <unistd.h>

/* newlib does not declare the legacy absolute break setter. */
int brk(void *addr);
int getentropy(void *buffer, size_t length);
int usleep(useconds_t useconds);
pid_t getpgrp(void);
int setpgid(pid_t pid, pid_t pgid);
pid_t setsid(void);
pid_t getsid(pid_t pid);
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

#endif
