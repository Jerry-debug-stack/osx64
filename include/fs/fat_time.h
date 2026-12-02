#ifndef OS_FAT_TIME_H
#define OS_FAT_TIME_H

#include <stdint.h>

/* FAT directory times are interpreted as UTC because osx64 has no per-mount
 * timezone. They have two-second write granularity and date-only access. */
int fat_time_encode(int64_t seconds, uint16_t *date, uint16_t *time);
int64_t fat_time_decode(uint16_t date, uint16_t time);

#endif
