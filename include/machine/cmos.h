#ifndef OS_MACHINE_CMOS_H
#define OS_MACHINE_CMOS_H

#include <stdint.h>

/* Read the hardware RTC as UTC seconds; the software clock may differ. */
int cmos_read_epoch_seconds(uint64_t *seconds);
/* Persist a UTC software-clock snapshot to the hardware RTC. */
int cmos_write_epoch_seconds(uint64_t seconds);

#endif
