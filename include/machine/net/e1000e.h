#ifndef OS_E1000E_H
#define OS_E1000E_H

#include <stdint.h>

int e1000e_probe(uint8_t bus, uint8_t slot, uint8_t function,
                 uint16_t device_id);

#endif
