#ifndef OS_RELEASE_SELECT_H
#define OS_RELEASE_SELECT_H

#include <stddef.h>
#include <stdint.h>

#define RELEASE_META "/root/.os"
#define RELEASE_STORE RELEASE_META "/releases"
#define RELEASE_SELECT_0 RELEASE_META "/select-0"
#define RELEASE_SELECT_1 RELEASE_META "/select-1"
/* Read-only compatibility for disks made before the grouped layout. */
#define RELEASE_OLD_STORE "/root/os-versions"
#define RELEASE_OLD_SELECT_0 "/root/.os-select-0"
#define RELEASE_OLD_SELECT_1 "/root/.os-select-1"
#define RELEASE_MAGIC 0x3152534fU /* OSR1 */
#define RELEASE_ID_LENGTH 9

typedef struct release_record {
    uint32_t magic;
    uint32_t generation;
    char id[16];
    uint32_t checksum;
} __attribute__((packed)) release_record_t;

static inline int release_id_valid(const char id[16])
{
    if (id[0] == 'l' && id[1] == 'e' && id[2] == 'g' &&
        id[3] == 'a' && id[4] == 'c' && id[5] == 'y') {
        return id[6] == 0;
    }
    if (id[0] != 'v' || id[RELEASE_ID_LENGTH] != 0) return 0;
    for (unsigned i = 1; i < RELEASE_ID_LENGTH; i++)
        if (!((id[i] >= '0' && id[i] <= '9') ||
              (id[i] >= 'a' && id[i] <= 'f'))) return 0;
    return 1;
}

static inline uint32_t release_checksum(const release_record_t *record)
{
    uint32_t hash = 2166136261U;
    const uint8_t *bytes = (const uint8_t *)record;
    for (size_t i = 0; i < offsetof(release_record_t, checksum); i++) {
        hash ^= bytes[i];
        hash *= 16777619U;
    }
    return hash;
}

static inline int release_record_valid(const release_record_t *record)
{
    if (record->magic != RELEASE_MAGIC || !record->generation ||
        !release_id_valid(record->id) ||
        record->checksum != release_checksum(record)) return 0;
    unsigned end = record->id[0] == 'l' ? 7 : RELEASE_ID_LENGTH + 1;
    for (unsigned i = end; i < sizeof(record->id); i++)
        if (record->id[i]) return 0;
    return 1;
}

#endif
