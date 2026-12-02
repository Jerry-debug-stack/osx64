#ifndef OS_MACHINE_ACPI_H
#define OS_MACHINE_ACPI_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

struct acpi_sdt_header {
    char signature[4];
    uint32_t length;
    uint8_t revision;
    uint8_t checksum;
    char oem_id[6];
    char oem_table_id[8];
    uint32_t oem_revision;
    uint32_t creator_id;
    uint32_t creator_revision;
} __attribute__((packed));

/* Tables returned here have a checked checksum and fit in the direct map. */
const struct acpi_sdt_header *acpi_table_at(uint64_t physical,
                                             size_t minimum_length);
const struct acpi_sdt_header *acpi_find_table(const char signature[4],
                                               size_t minimum_length,
                                               uint32_t index);
/* Multiboot2 may supply RSDP directly when EFI has no BIOS scan area. */
bool acpi_set_boot_rsdp(const void *data, size_t length);
void acpi_power_init(void);
int acpi_shutdown(void);

#endif
