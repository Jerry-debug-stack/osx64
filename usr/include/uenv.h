#ifndef OS_UENV_H
#define OS_UENV_H

extern char **environ;
void uenv_init(char *const envp[]);
char *getenv(const char *name);
int setenv(const char *name, const char *value, int overwrite);

#endif
