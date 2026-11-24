#ifndef OS_RELEASE_SELECT_H
#define OS_RELEASE_SELECT_H

#define RELEASE_STORE "/persist/os"
#define RELEASE_ID_LENGTH 9

static inline int release_id_valid(const char *id)
{
    if (!id || id[0] != 'v') return 0;
    for (unsigned i = 1; i < RELEASE_ID_LENGTH; i++)
        if (!((id[i] >= '0' && id[i] <= '9') ||
              (id[i] >= 'a' && id[i] <= 'f'))) return 0;
    return id[RELEASE_ID_LENGTH] == 0;
}

#endif
