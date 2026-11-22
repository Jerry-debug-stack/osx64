#include "machine/pcie/pcie.h"
#include "mm/mm.h"
#include "view/view.h"
#include "lib/string.h"
#include <stdint.h>
#include "const.h"
#include "lib/io.h"
#include "fs/sysfs.h"
#include "machine/net/e1000e.h"
#include "machine/apic.h"
#include "machine/cpu.h"

extern GLOBAL_CPU *cpus;

void *init_ahci_disk(int pcie_addr);
int init_uhci_controller(uint8_t bus, uint8_t dev, uint8_t func);
int init_ehci_controller(uint8_t bus, uint8_t dev, uint8_t func);
int init_xhci_controller(uint8_t bus, uint8_t dev, uint8_t func);
static void pci_match_driver(uint8_t bus, uint8_t dev, uint8_t func,
                             uint16_t vendor, uint16_t device,
                             uint8_t class, uint8_t subclass, uint8_t progif);
void init_ahci_mem(void);

static uint8_t next_msi_vector = MSI_VECTOR_FIRST;

int pci_enable_msi(uint32_t pci_addr, void (*handler)(void),
                   uint32_t target_cpu)
{
    if (target_cpu >= cpus->total_num)
        target_cpu = 0;
    if (!handler || next_msi_vector >= MSI_VECTOR_FIRST + MSI_VECTOR_COUNT ||
        !(read_pcie(MAKE_PCIE_ADDR_2(pci_addr, STATUS_COMMAND)) & (1U << 20)))
        return -1;
    uint8_t ptr = read_pcie(MAKE_PCIE_ADDR_2(pci_addr, 0x34)) & 0xff;
    for (unsigned depth = 0; depth < 48 && ptr; depth++) {
        if (ptr < 0x40 || (ptr & 3) || ptr > 0xf0)
            return -1;
        uint32_t cap = read_pcie(MAKE_PCIE_ADDR_2(pci_addr, ptr));
        if ((cap & 0xff) != 0x05) {
            ptr = (cap >> 8) & 0xff;
            continue;
        }
        uint16_t control = cap >> 16;
        uint32_t address = 0xfee00000U |
                           (cpus->physic_apic_id[target_cpu] << 12);
        unsigned data_at = ptr + ((control & (1U << 7)) ? 12 : 8);
        if (data_at > 0xfc) return -1;
        uint8_t vector = next_msi_vector;
        /* Firmware may have left MSI enabled; mask it before changing the
         * destination and vector. Device-specific sources remain masked. */
        write_pcie(MAKE_PCIE_ADDR_2(pci_addr, ptr),
                   (cap & 0xffffU) | ((uint32_t)(control & ~1U) << 16));
        if (set_msi_handler(vector, (uint64_t)handler))
            return -1;
        write_pcie(MAKE_PCIE_ADDR_2(pci_addr, (ptr + 4)), address);
        if (control & (1U << 7))
            write_pcie(MAKE_PCIE_ADDR_2(pci_addr, (ptr + 8)), 0);
        uint32_t data = read_pcie(MAKE_PCIE_ADDR_2(pci_addr, data_at));
        write_pcie(MAKE_PCIE_ADDR_2(pci_addr, data_at),
                   (data & 0xffff0000U) | vector);
        /* Request exactly one message; do not leave a firmware MME value. */
        control = (control & ~(7U << 4)) | 1U;
        write_pcie(MAKE_PCIE_ADDR_2(pci_addr, ptr),
                   (cap & 0xffffU) | ((uint32_t)control << 16));
        uint32_t command = read_pcie(MAKE_PCIE_ADDR_2(pci_addr,
                                                       STATUS_COMMAND));
        write_pcie(MAKE_PCIE_ADDR_2(pci_addr, STATUS_COMMAND),
                   (command & 0xffffU) | PCI_CMD_INTX_DISABLE);
        next_msi_vector++;
        return vector;
    }
    return -1;
}

static void pci_scan_function(uint8_t bus, uint8_t dev, uint8_t func)
{
    uint32_t addr = MAKE_PCIE_ADDR(bus, dev, func, 0);

    uint32_t vendor = read_pcie(addr);
    if (vendor == 0xffffffff)
        return;
    uint32_t cspr = read_pcie(MAKE_PCIE_ADDR_1(addr, 0, CLASSCODE_SUBCLASS_PROGIF_REVISIONID));
    uint8_t class = cspr >> 24;
    uint8_t subclass = (cspr >> 16) & 0xff;
    uint8_t progif = (cspr >> 8) & 0xff;
    uint32_t header = read_pcie(MAKE_PCIE_ADDR_2(addr, 0x0c));
    bool has_subsystem = ((header >> 16) & 0x7f) == 0;
    uint32_t subsystem = has_subsystem ?
        read_pcie(MAKE_PCIE_ADDR_2(addr, 0x2c)) : 0;
    if (sysfs_pci_register(bus, dev, func, vendor & 0xffff,
                           vendor >> 16, cspr >> 8, cspr & 0xff,
                           subsystem & 0xffff, subsystem >> 16,
                           has_subsystem) != 0)
        wb_printf("[  PCI  ] sysfs entry unavailable for %d:%d:%d\n",
                  bus, dev, func);
    wb_printf("[  PCI  ] %d:%d:%d class %x subclass %x progif %x\n", bus, dev, func, class, subclass, progif);
    pci_match_driver(bus, dev, func, vendor & 0xffff, vendor >> 16,
                     class, subclass, progif);
}

void enumerate_pcie_devices(void)
{
    init_ahci_mem();

    /* Let firmware handle each controller's OS-owned request. Disabling the
     * global legacy USB SMI before the EHCI/xHCI handoff can prevent BIOS
     * from releasing a controller that booted us from a USB disk. Each host
     * driver disables its own legacy SMI sources after ownership transfers. */

    for (uint16_t bus = 0; bus < 256; bus++)
    {
        for (uint8_t dev = 0; dev < 32; dev++)
        {
            uint32_t addr = MAKE_PCIE_ADDR(bus, dev, 0, 0);
            if (read_pcie(addr) == 0xffffffff)
                continue;
            uint32_t header = read_pcie(MAKE_PCIE_ADDR_1(addr, 0, BIST_HEADERTYPE_LATENCYTIMER_CACHELINESIZE));
            uint8_t header_type = (header >> 16) & 0xff;
            pci_scan_function(bus, dev, 0);
            if (header_type & 0x80)
            {
                for (uint8_t func = 1; func < 8; func++)
                    pci_scan_function(bus, dev, func);
            }
        }
    }
}

static void pci_match_driver(uint8_t bus, uint8_t dev, uint8_t func,
                             uint16_t vendor, uint16_t device,
                             uint8_t class, uint8_t subclass, uint8_t progif)
{
    switch (class)
    {

    case 0x02: // Ethernet controller
        if (subclass == 0 && vendor == 0x8086 &&
            (device == 0x1502 || device == 0x10d3))
            e1000e_probe(bus, dev, func, device);
        break;

    case 0x01: // Mass storage
        if (subclass == 0x06 && progif == 0x01)
            init_ahci_disk(MAKE_PCIE_ADDR(bus, dev, func, 0));
        break;

    case 0x0C:
        if (subclass == 0x03 && progif == 0x00) { // UHCI
            init_uhci_controller(bus, dev, func);
        }else if (subclass == 0x03 && progif == 0x20){ // EHCI
            init_ehci_controller(bus, dev, func);
        }else if (subclass == 0x03 && progif == 0x30){ // xHCI
            init_xhci_controller(bus, dev, func);
        }
        
        break;
    default:
        break;
    }
}

/// @brief 写入pcie配置空间
/// @param addr pcie地址
/// @param num 数值
void write_pcie(uint32_t addr, uint32_t num)
{
    __asm__ __volatile__("outl %%eax,%%dx;" ::"d"(PCIE_CONFIG_ADDRESS), "a"(PCIE_CONFIG_ENABLE | addr) : "memory");
    __asm__ __volatile__("outl %%eax,%%dx;" ::"d"(PCIE_CONFIG_DATA), "a"(num) : "memory");
}

/* The EHCI OS-owned semaphore occupies a byte adjacent to BIOS-owned. */
void write_pcie_byte(uint32_t addr, uint8_t value)
{
    __asm__ __volatile__("outl %%eax,%%dx" ::
                         "d"(PCIE_CONFIG_ADDRESS),
                         "a"(PCIE_CONFIG_ENABLE | (addr & ~3U)) : "memory");
    __asm__ __volatile__("outb %%al,%%dx" ::
                         "d"(PCIE_CONFIG_DATA + (addr & 3U)),
                         "a"(value) : "memory");
}

uint32_t read_pcie(uint32_t addr)
{
    uint32_t ret;
    __asm__ __volatile__("outl %%eax,%%dx;" ::"d"(PCIE_CONFIG_ADDRESS), "a"(PCIE_CONFIG_ENABLE | addr) : "memory");
    __asm__ __volatile__("inl %%dx,%%eax;" : "=a"(ret) : "d"(PCIE_CONFIG_DATA) :);
    return ret;
}
