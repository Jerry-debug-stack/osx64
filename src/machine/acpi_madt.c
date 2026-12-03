#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "const.h"
#include "view/view.h"
#include "machine/cpu.h"
#include "mm/mm.h"
#include "mm/page_pool.h"
#include "lib/string.h"
#include "machine/acpi.h"

extern MM_MANAGER mm;

GLOBAL_CPU *cpus;
// ACPI相关结构
struct rsdp_descriptor {
    char signature[8];
    uint8_t checksum;
    char oem_id[6];
    uint8_t revision;
    uint32_t rsdt_address;
} __attribute__((packed));

struct rsdp_descriptor_2 {
    struct rsdp_descriptor first_part;
    uint32_t length;
    uint64_t xsdt_address;
    uint8_t ext_checksum;
    uint8_t reserved[3];
} __attribute__((packed));

struct acpi_hpet {
    struct acpi_sdt_header header;
    uint32_t event_timer_block_id;
    uint8_t address_space_id;
    uint8_t reserved;
    uint16_t vendor_id;
    uint64_t base_address;
    uint8_t hpet_number;
    uint16_t minimum_tick;
    uint8_t page_protection;
} __attribute__((packed));

struct madt {
    struct acpi_sdt_header header;
    uint32_t local_controller_addr;
    uint32_t flags;
    // 后面跟着一系列子结构
} __attribute__((packed));

// Local APIC结构（类型0）
struct madt_local_apic {
    uint8_t type;   // 0x00
    uint8_t length; // 0x08
    uint8_t acpi_processor_id;
    uint8_t apic_id;
    uint32_t flags; // 第0位：启用标志
} __attribute__((packed));

_Static_assert(sizeof(struct rsdp_descriptor) == 20, "ACPI RSDP v1 layout");
_Static_assert(sizeof(struct rsdp_descriptor_2) == 36, "ACPI RSDP v2 layout");
_Static_assert(sizeof(struct acpi_hpet) == 56, "ACPI HPET table layout");
_Static_assert(sizeof(struct madt) == 44, "ACPI MADT header layout");
_Static_assert(sizeof(struct madt_local_apic) == 8, "ACPI local APIC entry layout");

struct madt *madt;
struct rsdp_descriptor *rsdp;
static struct rsdp_descriptor_2 boot_rsdp;
static bool boot_rsdp_valid;

// 验证ACPI表校验和
static bool validate_checksum(void *table, size_t length)
{
    uint8_t sum = 0;
    uint8_t *ptr = (uint8_t *)table;

    for (size_t i = 0; i < length; i++) {
        sum += ptr[i];
    }

    return (sum == 0);
}

bool acpi_set_boot_rsdp(const void *data, size_t length)
{
    if (!data || length < sizeof(struct rsdp_descriptor) || memcmp(data, "RSD PTR ", 8) != 0 ||
        !validate_checksum((void *)data, sizeof(struct rsdp_descriptor)))
        return false;
    const struct rsdp_descriptor *old = data;
    if (old->revision >= 2) {
        if (length < sizeof(boot_rsdp))
            return false;
        const struct rsdp_descriptor_2 *full = data;
        if (full->length < sizeof(boot_rsdp) || full->length > length ||
            !validate_checksum((void *)data, full->length))
            return false;
    }
    memset(&boot_rsdp, 0, sizeof(boot_rsdp));
    memcpy(&boot_rsdp, data,
           old->revision >= 2 ? sizeof(boot_rsdp) : sizeof(struct rsdp_descriptor));
    boot_rsdp_valid = true;
    return true;
}

static bool has_signature(const char *actual, const char *expected)
{
    for (size_t i = 0; i < 4; i++)
        if (actual[i] != expected[i])
            return false;
    return true;
}

static struct rsdp_descriptor *scan_rsdp(uint32_t base, uint32_t size)
{
    for (uint32_t offset = 0; offset + sizeof(struct rsdp_descriptor) <= size; offset += 16) {
        uint8_t *ptr = easy_phy2linear((uint64_t)base + offset);
        struct rsdp_descriptor *rsdp = (struct rsdp_descriptor *)ptr;

        // 检查签名
        if (rsdp->signature[0] == 'R' && rsdp->signature[1] == 'S' && rsdp->signature[2] == 'D' &&
            rsdp->signature[3] == ' ' && rsdp->signature[4] == 'P' && rsdp->signature[5] == 'T' &&
            rsdp->signature[6] == 'R' && rsdp->signature[7] == ' ') {

            // 验证校验和
            if (validate_checksum(rsdp, sizeof(struct rsdp_descriptor))) {
                return rsdp;
            }
        }
    }

    return NULL;
}

// BIOS先在EBDA的前1 KiB放置RSDP，也可能放在0xE0000-0xFFFFF。
static struct rsdp_descriptor *find_rsdp(void)
{
    if (boot_rsdp_valid)
        return &boot_rsdp.first_part;
    uint16_t ebda_segment = *(uint16_t *)easy_phy2linear(0x40e);
    uint32_t ebda = (uint32_t)ebda_segment << 4;
    struct rsdp_descriptor *found = NULL;
    if (ebda >= 0x400 && ebda <= 0x9fc00)
        found = scan_rsdp(ebda, 1024);
    return found ? found : scan_rsdp(0xe0000, 0x20000);
}

// 读取表头之前先确认它在已经建立的物理直映范围内；再验证长度和校验和。
const struct acpi_sdt_header *acpi_table_at(uint64_t address, size_t minimum_length)
{
    uint64_t mapped_end = (mm.highest_physical_address + 0x1fffffUL) & ~0x1fffffUL;
    if (!address || address > mapped_end || sizeof(struct acpi_sdt_header) > mapped_end - address)
        return NULL;

    const struct acpi_sdt_header *header = easy_phy2linear(address);
    if (header->length < minimum_length || header->length > mapped_end - address ||
        !validate_checksum((void *)header, header->length))
        return NULL;
    return header;
}

const struct acpi_sdt_header *acpi_find_table(const char signature[4], size_t minimum_length,
                                              uint32_t index)
{
    if (!rsdp)
        return NULL;
    const struct acpi_sdt_header *rsdt = acpi_table_at(rsdp->rsdt_address, sizeof(*rsdt));
    if (!rsdt || !has_signature(rsdt->signature, "RSDT") ||
        (rsdt->length - sizeof(*rsdt)) % sizeof(uint32_t))
        return NULL;
    const uint32_t *entries = (const uint32_t *)((const uint8_t *)rsdt + sizeof(*rsdt));
    uint32_t count = (rsdt->length - sizeof(*rsdt)) / sizeof(uint32_t);
    for (uint32_t i = 0; i < count; i++) {
        const struct acpi_sdt_header *table = acpi_table_at(entries[i], minimum_length);
        if (table && has_signature(table->signature, signature) && !index--)
            return table;
    }
    return NULL;
}

// 查找MADT表
static struct madt *find_madt(void)
{
    if (!rsdp) {
        return NULL;
    }

    // 获取RSDT地址
    const struct acpi_sdt_header *rsdt =
        acpi_table_at(rsdp->rsdt_address, sizeof(struct acpi_sdt_header));
    if (!rsdt || !has_signature(rsdt->signature, "RSDT") ||
        (rsdt->length - sizeof(*rsdt)) % sizeof(uint32_t)) {
        return NULL;
    }

    // 计算RSDT中的条目数
    uint32_t entry_count = (rsdt->length - sizeof(struct acpi_sdt_header)) / 4;
    uint32_t *entries = (uint32_t *)((uintptr_t)rsdt + sizeof(struct acpi_sdt_header));

    // 查找APIC表
    for (uint32_t i = 0; i < entry_count; i++) {
        const struct acpi_sdt_header *header = acpi_table_at(entries[i], sizeof(struct madt));
        if (!header)
            continue;

        if (has_signature(header->signature, "APIC")) {
            return (struct madt *)header;
        }
    }
    return NULL;
}

extern uint64_t hpet_base;
// 查找HPET表
static void init_hpet_from_acpi(void)
{
    if (!rsdp)
        return;

    const struct acpi_sdt_header *rsdt =
        acpi_table_at(rsdp->rsdt_address, sizeof(struct acpi_sdt_header));
    if (!rsdt || !has_signature(rsdt->signature, "RSDT") ||
        (rsdt->length - sizeof(*rsdt)) % sizeof(uint32_t))
        return;

    uint32_t entry_count = (rsdt->length - sizeof(struct acpi_sdt_header)) / 4;
    uint32_t *entries = (uint32_t *)((uintptr_t)rsdt + sizeof(struct acpi_sdt_header));

    for (uint32_t i = 0; i < entry_count; i++) {
        const struct acpi_sdt_header *header = acpi_table_at(entries[i], sizeof(struct acpi_hpet));
        if (!header)
            continue;
        if (has_signature(header->signature, "HPET")) {

            struct acpi_hpet *hpet_table = (struct acpi_hpet *)header;
            uint64_t mapped_end = (mm.highest_physical_address + 0x1fffffUL) & ~0x1fffffUL;
            // This driver accesses HPET registers as MMIO through the direct map.
            if (hpet_table->address_space_id != 0 || !hpet_table->base_address ||
                hpet_table->base_address > mapped_end ||
                0x120 > mapped_end - hpet_table->base_address)
                continue;
            // base_address字段是物理地址，需要转换为线性地址供后续访问
            hpet_base = (uint64_t)easy_phy2linear(hpet_table->base_address);

            wb_printf("[  HPET ] Found HPET table, base linear address: %#lx\n", hpet_base);
            return;
        }
    }
    wb_printf("[  HPET ] No usable HPET table found\n");
}

// 通过MADT统计处理器
static bool alloc_logic_cpu_id(void)
{
    // 遍历MADT中的条目
    uint8_t *madt_end = (uint8_t *)madt + madt->header.length;
    uint8_t *entry = (uint8_t *)madt + sizeof(struct madt);

    while (entry < madt_end) {
        if ((size_t)(madt_end - entry) < 2)
            return false;
        uint8_t type = entry[0];
        uint8_t length = entry[1];
        if (length < 2 || length > (size_t)(madt_end - entry))
            return false;

        if (type == 0x00) { // Local APIC
            if (length < sizeof(struct madt_local_apic))
                return false;
            struct madt_local_apic *local_apic = (struct madt_local_apic *)entry;
            if (!(local_apic->flags & 1)) {
                entry += length;
                continue;
            }
            for (uint32_t i = 0; i < cpus->total_num; i++)
                if (cpus->physic_apic_id[i] == local_apic->apic_id)
                    return false;
            if (cpus->total_num == MAX_CPU_NUM)
                return false;
            cpus->physic_apic_id[cpus->total_num] = local_apic->apic_id;
            cpus->total_num++;
        }
        // 移动到下一个条目
        entry += length;
    }
    return cpus->total_num != 0;
}

uint32_t get_logic_cpu_id_bootstrap(void)
{
    /* MADT type-0 entries contain 8-bit xAPIC IDs. Read the processor's
     * initial ID from CPUID, independent of the local APIC MMIO mapping. */
    uint32_t eax, ebx, ecx, edx;
    __asm__ __volatile__("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1), "c"(0));
    uint32_t apic_id = ebx >> 24;
    for (uint32_t i = 0; i < cpus->total_num; i++) {
        if (cpus->physic_apic_id[i] == apic_id)
            return i;
    }
    // wb_printf("[ PANIC ] Logic cpu id get failed!!!");
    halt();
}

void init_acpi_madt(void)
{
    cpus = kmalloc(sizeof(GLOBAL_CPU));
    memset(cpus, 0, sizeof(GLOBAL_CPU));
    rsdp = find_rsdp();
    if (!rsdp) {
        wb_printf("[ PANIC ] rsdp not found!!!");
        halt();
    }
    madt = find_madt();
    if (!madt) {
        wb_printf("[ PANIC ] madt not found!!!");
        halt();
    }
    cpus->total_num = 0;
    if (!alloc_logic_cpu_id()) {
        wb_printf("[ PANIC ] invalid MADT processor entries\n");
        halt();
    }
    // 如果需要在更多核数的情况下快速查找,应当对physic_apic_id排序
    for (size_t i = 0; i < cpus->total_num; i++) {
        wb_printf("[  CPU  ] alloc logic id %d for cpu apic %#x\n", i, cpus->physic_apic_id[i]);
    }
    wb_printf("[  CPU  ] %d CPUs in total\n", cpus->total_num);
    init_hpet_from_acpi();
}
