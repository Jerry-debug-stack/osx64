#include "machine/acpi.h"
#include "const.h"
#include "uconst.h"
#include "lib/io.h"
#include "lib/timer.h"
#include "view/view.h"

/* FADT offsets from ACPI 6.x Table 5.9. The legacy PM1 control registers
 * are 16-bit System I/O; this driver also accepts equivalent extended GAS. */
#define FADT_DSDT           40
#define FADT_SMI_CMD        48
#define FADT_ACPI_ENABLE    52
#define FADT_PM1A_CNT       64
#define FADT_PM1B_CNT       68
#define FADT_PM1_CNT_LEN    89
#define FADT_FLAGS          112
#define FADT_X_DSDT        140
#define FADT_X_PM1A_CNT    172
#define FADT_X_PM1B_CNT    184
#define FADT_HW_REDUCED (1U << 20)
#define PM1_SCI_EN       0x0001
#define PM1_SLP_TYP_MASK 0x1c00
#define PM1_SLP_EN       0x2000

static struct {
    uint16_t pm1a;
    uint16_t pm1b;
    uint16_t smi_cmd;
    uint8_t acpi_enable;
    uint8_t typa;
    uint8_t typb;
    uint8_t ready;
} s5;

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t le64(const uint8_t *p)
{
    return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
}

static uint16_t pm1_port(const uint8_t *fadt, uint32_t length,
                          uint32_t legacy, uint32_t extended)
{
    if (length >= extended + 12 && le64(fadt + extended + 4)) {
        const uint8_t *gas = fadt + extended;
        uint64_t address = le64(gas + 4);
        if (gas[0] == 1 && gas[1] >= 16 && gas[2] == 0 &&
            (gas[3] == 0 || gas[3] == 2) && address <= UINT16_MAX)
            return (uint16_t)address;
    }
    uint32_t port = le32(fadt + legacy);
    return port && port <= UINT16_MAX ? (uint16_t)port : 0;
}

static int aml_integer(const uint8_t *aml, size_t end, size_t *position,
                        uint8_t *value)
{
    if (*position >= end) return -1;
    uint8_t opcode = aml[(*position)++];
    uint64_t number = 0;
    unsigned bytes = 0;
    switch (opcode) {
    case 0x00: break; /* ZeroOp */
    case 0x01: number = 1; break; /* OneOp */
    case 0x0a: bytes = 1; break; /* BytePrefix */
    case 0x0b: bytes = 2; break; /* WordPrefix */
    case 0x0c: bytes = 4; break; /* DWordPrefix */
    case 0x0e: bytes = 8; break; /* QWordPrefix */
    default: return -1;
    }
    if (bytes > end - *position) return -1;
    for (unsigned i = 0; i < bytes; i++)
        number |= (uint64_t)aml[(*position)++] << (8 * i);
    if (number > 7) return -1;
    *value = number;
    return 0;
}

static int aml_package_length(const uint8_t *aml, size_t end,
                               size_t *position, size_t *package_end)
{
    if (*position >= end) return -1;
    size_t start = *position;
    uint8_t lead = aml[(*position)++];
    unsigned extra = lead >> 6;
    if (extra > end - *position) return -1;
    uint32_t length = extra ? lead & 0x0f : lead & 0x3f;
    for (unsigned i = 0; i < extra; i++)
        length |= (uint32_t)aml[(*position)++] << (4 + 8 * i);
    if (length < *position - start || length > end - start)
        return -1;
    *package_end = start + length;
    return 0;
}

static int table_s5(const struct acpi_sdt_header *table,
                     uint8_t *typa, uint8_t *typb)
{
    if (!table || table->length > 1024 * 1024) return -1;
    const uint8_t *aml = (const uint8_t *)table;
    size_t end = table->length;
    for (size_t i = sizeof(*table); i + 9 < end; i++) {
        if (aml[i] != 0x08) continue; /* NameOp */
        size_t name = i + 1;
        if (aml[name] == 0x5c) name++; /* optional root prefix */
        if (name + 5 >= end || aml[name] != '_' || aml[name + 1] != 'S' ||
            aml[name + 2] != '5' || aml[name + 3] != '_' ||
            aml[name + 4] != 0x12) /* PackageOp */
            continue;
        size_t pos = name + 5;
        size_t package_end;
        if (aml_package_length(aml, end, &pos, &package_end) != 0 ||
            pos >= package_end || aml[pos++] < 2 ||
            aml_integer(aml, package_end, &pos, typa) != 0 ||
            aml_integer(aml, package_end, &pos, typb) != 0)
            continue;
        return 0;
    }
    return -1;
}

void acpi_power_init(void)
{
    const struct acpi_sdt_header *header =
        acpi_find_table("FACP", 116, 0);
    if (!header) goto unavailable;
    const uint8_t *fadt = (const uint8_t *)header;
    if (le32(fadt + FADT_FLAGS) & FADT_HW_REDUCED ||
        fadt[FADT_PM1_CNT_LEN] < 2)
        goto unavailable;
    uint16_t pm1a = pm1_port(fadt, header->length, FADT_PM1A_CNT,
                              FADT_X_PM1A_CNT);
    uint16_t pm1b = pm1_port(fadt, header->length, FADT_PM1B_CNT,
                              FADT_X_PM1B_CNT);
    if (!pm1a) goto unavailable;
    uint64_t dsdt_address = header->length >= FADT_X_DSDT + 8 ?
                            le64(fadt + FADT_X_DSDT) : 0;
    if (!dsdt_address) dsdt_address = le32(fadt + FADT_DSDT);
    const struct acpi_sdt_header *dsdt =
        acpi_table_at(dsdt_address, sizeof(*dsdt));
    uint8_t typa, typb;
    int found = dsdt && dsdt->signature[0] == 'D' &&
                dsdt->signature[1] == 'S' && dsdt->signature[2] == 'D' &&
                dsdt->signature[3] == 'T' &&
                table_s5(dsdt, &typa, &typb) == 0;
    for (uint32_t i = 0; !found && i < 32; i++) {
        const struct acpi_sdt_header *ssdt =
            acpi_find_table("SSDT", sizeof(*ssdt), i);
        if (!ssdt) break;
        found = table_s5(ssdt, &typa, &typb) == 0;
    }
    if (!found) goto unavailable;
    s5.pm1a = pm1a;
    s5.pm1b = pm1b;
    s5.typa = typa;
    s5.typb = typb;
    uint32_t smi = le32(fadt + FADT_SMI_CMD);
    s5.smi_cmd = smi <= UINT16_MAX ? (uint16_t)smi : 0;
    s5.acpi_enable = fadt[FADT_ACPI_ENABLE];
    s5.ready = 1;
    wb_printf("[ ACPI  ] S5 PM1a %#x type %u, PM1b %#x type %u\n",
              s5.pm1a, s5.typa, s5.pm1b, s5.typb);
    return;
unavailable:
    wb_printf("[ ACPI  ] S5 power-off unavailable\n");
}

int acpi_shutdown(void)
{
    if (!s5.ready) return OS_ERR_UNAVAILABLE;
    if (!(io_inword(s5.pm1a) & PM1_SCI_EN)) {
        if (!s5.smi_cmd || !s5.acpi_enable) return OS_ERR_UNAVAILABLE;
        io_outbyte(s5.smi_cmd, s5.acpi_enable);
        int enabled = 0;
        for (unsigned i = 0; i < 1000; i++) {
            if (io_inword(s5.pm1a) & PM1_SCI_EN) { enabled = 1; break; }
            hpet_udelay(1000);
        }
        if (!enabled) return OS_ERR_TIMEOUT;
    }
    wb_printf("[ POWER ] requesting ACPI S5\n");
    uint8_t interrupts = io_cli();
    uint16_t value = io_inword(s5.pm1a);
    value = (value & ~(PM1_SLP_TYP_MASK | PM1_SLP_EN)) |
            ((uint16_t)s5.typa << 10) | PM1_SLP_EN;
    io_outword(s5.pm1a, value);
    if (s5.pm1b) {
        value = io_inword(s5.pm1b);
        value = (value & ~(PM1_SLP_TYP_MASK | PM1_SLP_EN)) |
                ((uint16_t)s5.typb << 10) | PM1_SLP_EN;
        io_outword(s5.pm1b, value);
    }
    hpet_udelay(1000000);
    io_set_intr(interrupts);
    wb_printf("[ POWER ] ACPI S5 request did not power off\n");
    return OS_ERR_IO;
}
