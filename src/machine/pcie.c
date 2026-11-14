#include "machine/pcie/pcie.h"
#include "mm/mm.h"
#include "view/view.h"
#include "lib/string.h"
#include <stdint.h>
#include "const.h"
#include "lib/io.h"
#include "fs/sysfs.h"

void *init_ahci_disk(int pcie_addr);
int init_uhci_controller(uint8_t bus, uint8_t dev, uint8_t func);
int init_ehci_controller(uint8_t bus, uint8_t dev, uint8_t func);
int init_xhci_controller(uint8_t bus, uint8_t dev, uint8_t func);
static void pci_match_driver(uint8_t bus, uint8_t dev, uint8_t func, uint8_t class, uint8_t subclass, uint8_t progif);
void init_ahci_mem(void);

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
    if (sysfs_pci_register(bus, dev, func, vendor & 0xffff,
                           vendor >> 16, cspr >> 8) != 0)
        wb_printf("[  PCI  ] sysfs entry unavailable for %d:%d:%d\n",
                  bus, dev, func);
    wb_printf("[  PCI  ] %d:%d:%d class %x subclass %x progif %x\n", bus, dev, func, class, subclass, progif);
    pci_match_driver(bus, dev, func, class, subclass, progif);
}

void enumerate_pcie_devices(void)
{
    init_ahci_mem();

    uint32_t lpc_addr = MAKE_PCIE_ADDR(0, 0x1F, 0, 0);
    uint32_t pmbase = read_pcie(lpc_addr + 0x40) & 0xFF80; // 获取 PMBASE
    if (pmbase) {
        // 读取 SMI_EN
        uint32_t smi_en = io_indword(pmbase + 0x30);
        // 禁用 USB Legacy SMI
        smi_en &= ~((1 << 3) | (1 << 17)); // 关闭 LEGACY_USB_EN 和 LEGACY_USB2_EN
        io_outdword(pmbase + 0x30, smi_en);
        // 清除挂起的 USB SMI 状态（如果有）
        io_outdword(pmbase + 0x34, (1 << 3) | (1 << 17));
    }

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

static void pci_match_driver(uint8_t bus, uint8_t dev, uint8_t func, uint8_t class, uint8_t subclass, uint8_t progif)
{
    switch (class)
    {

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
