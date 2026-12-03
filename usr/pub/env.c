#include "uenv.h"
#include "sysapi.h"
#include "mem.h"
#include "ustring.h"
#include "exec_args.h"

static char *entries[EXEC_MAX_ARGS + 1];
static char *owned[EXEC_MAX_ARGS];
char **environ = entries;

void uenv_init(char *const envp[])
{
    unsigned i = 0;
    if (envp) {
        while (i < EXEC_MAX_ARGS && envp[i]) {
            entries[i] = envp[i];
            i++;
        }
    }
    entries[i] = NULL;
}

static int key_matches(const char *entry, const char *name, size_t length)
{
    return strncmp(entry, name, length) == 0 && entry[length] == '=';
}

char *getenv(const char *name)
{
    if (!name || !*name)
        return NULL;
    size_t length = strlen(name);
    for (unsigned i = 0; entries[i]; i++)
        if (key_matches(entries[i], name, length))
            return entries[i] + length + 1;
    return NULL;
}

int setenv(const char *name, const char *value, int overwrite)
{
    if (!name || !*name || !value)
        return -1;
    size_t key_len = strlen(name);
    for (size_t i = 0; i < key_len; i++)
        if (name[i] == '=')
            return -1;
    unsigned i = 0;
    while (entries[i] && !key_matches(entries[i], name, key_len))
        i++;
    if (entries[i] && !overwrite)
        return 0;
    if (i == EXEC_MAX_ARGS)
        return -1;
    size_t value_len = strlen(value);
    if (key_len + value_len + 2 > EXEC_ARG_BYTES_LIMIT)
        return -1;
    char *new_entry = malloc(key_len + value_len + 2);
    if (!new_entry)
        return -1;
    memcpy(new_entry, name, key_len);
    new_entry[key_len] = '=';
    memcpy(new_entry + key_len + 1, value, value_len + 1);
    int appended = entries[i] == NULL;
    if (owned[i])
        free(owned[i]);
    entries[i] = owned[i] = new_entry;
    if (appended)
        entries[i + 1] = NULL;
    return 0;
}

int execv(const char *path, char *const argv[])
{
    return execve(path, argv, environ);
}
