#include "machine/net/e1000e.h"
#include "machine/pcie/pcie.h"
#include "net/net.h"
#include "mm/mm.h"
#include "const.h"
#include "lib/io.h"
#include "lib/safelist.h"
#include "lib/string.h"
#include "lib/timer.h"
#include "view/view.h"
#include "machine/apic.h"
#include "machine/cpu.h"

extern GLOBAL_CPU *cpus;

/* 82579LM (PCH2) and QEMU's 82574L share these descriptor registers. */
#define E1000_MMIO_BYTES 0x20000
#define E1000_RING_COUNT 16
#define REG_CTRL   0x0000
#define REG_STATUS 0x0008
#define REG_CTRL_EXT 0x0018
#define REG_FEXTNVM3 0x003c
#define REG_ICR    0x00c0
#define REG_IMS    0x00d0
#define REG_IMC    0x00d8
#define REG_RCTL   0x0100
#define REG_PBA    0x1000
#define REG_EXTCNF_CTRL 0x0f00
#define REG_FWSM   0x5b54
#define REG_KABGTXD 0x3004
#define REG_TCTL   0x0400
#define REG_TIPG   0x0410
#define REG_RDBAL  0x2800
#define REG_RDBAH  0x2804
#define REG_RDLEN  0x2808
#define REG_RDH    0x2810
#define REG_RDT    0x2818
#define REG_TDBAL  0x3800
#define REG_TDBAH  0x3804
#define REG_TDLEN  0x3808
#define REG_TDH    0x3810
#define REG_TDT    0x3818
#define REG_TXDCTL 0x3828
#define REG_TXDCTL1 0x3928
#define REG_TARC   0x3840
#define REG_TARC1  0x3940
#define REG_RAL0   0x5400
#define REG_RAH0   0x5404
#define CTRL_SLU   (1U << 6)
#define CTRL_GIO_MASTER_DISABLE (1U << 2)
#define CTRL_RST   (1U << 26)
#define CTRL_PHY_RST (1U << 31)
#define CTRL_EXT_RO_DIS (1U << 17)
#define CTRL_EXT_PHYPDEN (1U << 20)
#define CTRL_EXT_DRV_LOAD (1U << 28)
#define STATUS_GIO_MASTER_ENABLE (1U << 19)
#define STATUS_LAN_INIT_DONE (1U << 9)
#define STATUS_PHYRA (1U << 10)
#define FWSM_RSPCIPHY (1U << 6)
#define FWSM_FW_VALID (1U << 15)
#define EXTCNF_GATE_PHY_CFG (1U << 7)
#define FEXTNVM3_PHY_CFG_COUNTER_MASK 0x0c000000U
#define FEXTNVM3_PHY_CFG_COUNTER_50MS 0x08000000U
#define KABGTXD_BGSQLBIAS 0x00050000U
#define RCTL_EN    (1U << 1)
#define RCTL_BAM   (1U << 15)
#define RCTL_SECRC (1U << 26)
#define TCTL_EN    (1U << 1)
#define TCTL_PSP   (1U << 3)
#define TCTL_RTLC  (1U << 24)
#define TCTL_CT_MASK (0xffU << 4)
#define TCTL_COLD_MASK (0x3ffU << 12)
#define TX_CMD_EOP  (1U << 0)
#define TX_CMD_IFCS (1U << 1)
#define TX_CMD_RS   (1U << 3)
#define DESC_DD    1U
#define RX_EOP     2U
#define ICR_LSC    (1U << 2)
#define ICR_RXO    (1U << 6)
#define ICR_RXT0   (1U << 7)
#define E1000E_RX_IRQS (ICR_LSC | ICR_RXO | ICR_RXT0)

typedef struct e1000_rx_desc {
    uint64_t address;
    uint16_t length;
    uint16_t checksum;
    uint8_t status;
    uint8_t errors;
    uint16_t special;
} __attribute__((packed)) e1000_rx_desc_t;

typedef struct e1000_tx_desc {
    uint64_t address;
    uint16_t length;
    uint8_t checksum_offset;
    uint8_t command;
    uint8_t status;
    uint8_t checksum_start;
    uint16_t special;
} __attribute__((packed)) e1000_tx_desc_t;

typedef struct e1000e_device {
    struct e1000e_device *next;
    volatile uint8_t *mmio;
    uint64_t rx_ring_phy;
    uint64_t tx_ring_phy;
    volatile e1000_rx_desc_t *rx_ring;
    volatile e1000_tx_desc_t *tx_ring;
    uint64_t rx_pages[E1000_RING_COUNT];
    uint64_t tx_pages[E1000_RING_COUNT];
    uint16_t rx_next;
    uint16_t tx_next;
    spinlock_t tx_lock;
    net_device_t netdev;
} e1000e_device_t;

/* PCI discovery is serialized at boot. Devices stay registered for life. */
static e1000e_device_t *nics;
static uint32_t reg_read(e1000e_device_t *dev, uint32_t offset);

static void e1000e_irq(void)
{
    CPU_ITEM *cpu = &cpus->items[get_logic_cpu_id()];
    uint64_t count = __atomic_add_fetch(&cpu->irq_net_count, 1,
                                         __ATOMIC_RELAXED);
    bool sample = (count & 63U) == 1;
    uint64_t started = sample ? hpet_counter_now() : 0;
    for (e1000e_device_t *dev = nics; dev; dev = dev->next) {
        if (reg_read(dev, REG_ICR) & E1000E_RX_IRQS)
            net_irq_notify();
    }
    if (sample) {
        uint64_t delta = hpet_elapsed_ticks(started, hpet_counter_now());
        __atomic_fetch_add(&cpu->irq_net_sample_ticks, delta,
                           __ATOMIC_RELAXED);
        __atomic_fetch_add(&cpu->irq_net_samples, 1, __ATOMIC_RELAXED);
    }
    set_EOI();
}

static uint32_t reg_read(e1000e_device_t *dev, uint32_t offset)
{
    return *(volatile uint32_t *)(dev->mmio + offset);
}

static void reg_write(e1000e_device_t *dev, uint32_t offset, uint32_t value)
{
    *(volatile uint32_t *)(dev->mmio + offset) = value;
}

/* PCH2 reset order follows e1000_reset_hw_ich8lan in Intel's e1000e driver.
 * The firmware may withhold PHY reset ownership; MAC reset is still allowed.
 */
static int reset_pch2(e1000e_device_t *dev)
{
    reg_write(dev, REG_CTRL,
              reg_read(dev, REG_CTRL) | CTRL_GIO_MASTER_DISABLE);
    unsigned i;
    for (i = 0; i < 800; i++) {
        if (!(reg_read(dev, REG_STATUS) & STATUS_GIO_MASTER_ENABLE))
            break;
        hpet_udelay(150);
    }
    if (i == 800) {
        wb_printf("[ E1000E] PCIe master did not quiesce before reset\n");
        return -1;
    }

    reg_write(dev, REG_IMC, UINT32_MAX);
    reg_write(dev, REG_RCTL, 0);
    reg_write(dev, REG_TCTL, TCTL_PSP);
    (void)reg_read(dev, REG_STATUS); /* Flush posted writes before reset. */
    hpet_udelay(10000);
    /* The e1000_pch2_info profile reserves 26 KB for receive buffering. */
    reg_write(dev, REG_PBA, 26);

    uint32_t fwsm = 0;
    for (i = 0; i <= 30; i++) {
        fwsm = reg_read(dev, REG_FWSM);
        if (fwsm & FWSM_RSPCIPHY)
            break;
        if (i != 30)
            hpet_udelay(10000);
    }
    int phy_reset = (fwsm & FWSM_RSPCIPHY) != 0;
    int non_managed = !(fwsm & FWSM_FW_VALID);
    if (phy_reset && non_managed)
        reg_write(dev, REG_EXTCNF_CTRL,
                  reg_read(dev, REG_EXTCNF_CTRL) | EXTCNF_GATE_PHY_CFG);

    uint32_t ctrl = reg_read(dev, REG_CTRL);
    if (phy_reset)
        ctrl |= CTRL_PHY_RST;
    reg_write(dev, REG_CTRL, ctrl | CTRL_RST);
    /* A read immediately after the reset write can hang this PCH MAC. */
    hpet_udelay(20000);

    uint32_t fextnvm3 = reg_read(dev, REG_FEXTNVM3);
    fextnvm3 &= ~FEXTNVM3_PHY_CFG_COUNTER_MASK;
    reg_write(dev, REG_FEXTNVM3,
              fextnvm3 | FEXTNVM3_PHY_CFG_COUNTER_50MS);

    for (i = 0; i < 200; i++) {
        if (!(reg_read(dev, REG_CTRL) & CTRL_RST))
            break;
        hpet_udelay(1000);
    }
    if (i == 200)
        return -1;

    if (phy_reset) {
        hpet_udelay(10000); /* Generic get_cfg_done settling delay. */
        for (i = 0; i < 1500; i++) {
            if (reg_read(dev, REG_STATUS) & STATUS_LAN_INIT_DONE)
                break;
            hpet_udelay(100);
        }
        if (i == 1500)
            wb_printf("[ E1000E] PHY configuration completion timed out\n");
        reg_write(dev, REG_STATUS,
                  reg_read(dev, REG_STATUS) &
                  ~(STATUS_LAN_INIT_DONE | STATUS_PHYRA));
        if (non_managed) {
            hpet_udelay(10000);
            reg_write(dev, REG_EXTCNF_CTRL,
                      reg_read(dev, REG_EXTCNF_CTRL) & ~EXTCNF_GATE_PHY_CFG);
        }
    }

    reg_write(dev, REG_IMC, UINT32_MAX);
    (void)reg_read(dev, REG_ICR);
    reg_write(dev, REG_KABGTXD,
              reg_read(dev, REG_KABGTXD) | KABGTXD_BGSQLBIAS);
    if (reg_read(dev, REG_CTRL) & CTRL_GIO_MASTER_DISABLE)
        return -1;
    wb_printf("[ E1000E] PCH2 reset: FWSM=%#x PHY=%s config=%s\n",
              fwsm, phy_reset ? "reset" : "firmware-owned",
              phy_reset ? (i < 1500 ? "done" : "timeout") : "preserved");
    return 0;
}

static void free_dma(e1000e_device_t *dev)
{
    for (unsigned i = 0; i < E1000_RING_COUNT; i++) {
        if (dev->rx_pages[i])
            free_n_pages_4k(1, dev->rx_pages[i]);
        if (dev->tx_pages[i])
            free_n_pages_4k(1, dev->tx_pages[i]);
    }
    if (dev->rx_ring_phy)
        free_n_pages_4k(1, dev->rx_ring_phy);
    if (dev->tx_ring_phy)
        free_n_pages_4k(1, dev->tx_ring_phy);
}

static int allocate_dma(e1000e_device_t *dev)
{
    dev->rx_ring_phy = alloc_n_pages_4k_dma32(1);
    dev->tx_ring_phy = alloc_n_pages_4k_dma32(1);
    if (!dev->rx_ring_phy || !dev->tx_ring_phy)
        return -1;
    dev->rx_ring = easy_phy2linear(dev->rx_ring_phy);
    dev->tx_ring = easy_phy2linear(dev->tx_ring_phy);
    memset((void *)dev->rx_ring, 0, 4096);
    memset((void *)dev->tx_ring, 0, 4096);
    for (unsigned i = 0; i < E1000_RING_COUNT; i++) {
        dev->rx_pages[i] = alloc_n_pages_4k_dma32(1);
        dev->tx_pages[i] = alloc_n_pages_4k_dma32(1);
        if (!dev->rx_pages[i] || !dev->tx_pages[i])
            return -1;
        dev->rx_ring[i].address = dev->rx_pages[i];
        dev->tx_ring[i].address = dev->tx_pages[i];
        dev->tx_ring[i].status = DESC_DD;
    }
    clflush_range((void *)dev->rx_ring, E1000_RING_COUNT * sizeof(*dev->rx_ring));
    clflush_range((void *)dev->tx_ring, E1000_RING_COUNT * sizeof(*dev->tx_ring));
    return 0;
}

static int e1000e_send(void *context, const uint8_t *frame, size_t length)
{
    e1000e_device_t *dev = context;
    if (!frame || length < 14 || length > NET_ETH_FRAME_MAX)
        return -1;
    /* A stalled sender must not hold a second caller in the NIC path. */
    if (!spin_trylock(&dev->tx_lock))
        return -1;
    volatile e1000_tx_desc_t *desc = &dev->tx_ring[dev->tx_next];
    if (!(desc->status & DESC_DD)) {
        spin_unlock(&dev->tx_lock);
        return -1;
    }
    void *buffer = easy_phy2linear(dev->tx_pages[dev->tx_next]);
    memcpy(buffer, frame, length);
    clflush_range(buffer, length);
    desc->length = length;
    desc->checksum_offset = 0;
    desc->checksum_start = 0;
    desc->special = 0;
    desc->command = TX_CMD_EOP | TX_CMD_IFCS | TX_CMD_RS;
    desc->status = 0;
    clflush_range((void *)desc, sizeof(*desc));
    __atomic_thread_fence(__ATOMIC_RELEASE);
    dev->tx_next = (dev->tx_next + 1) % E1000_RING_COUNT;
    reg_write(dev, REG_TDT, dev->tx_next);
    spin_unlock(&dev->tx_lock);
    return 0;
}

static int e1000e_link_up(void *context)
{
    e1000e_device_t *dev = context;
    return (reg_read(dev, REG_STATUS) & 2) != 0 &&
           (reg_read(dev, REG_TCTL) & TCTL_EN) != 0;
}

static unsigned e1000e_poll(void *context)
{
    e1000e_device_t *dev = context;
    /* PCH2 starts with link down. Enable TX only after PHY link comes up. */
    uint32_t tctl = reg_read(dev, REG_TCTL);
    int link = (reg_read(dev, REG_STATUS) & 2) != 0;
    if (link && !(tctl & TCTL_EN)) {
        reg_write(dev, REG_TCTL, tctl | TCTL_EN);
        (void)reg_read(dev, REG_TCTL);
        return 0; /* Do not queue a frame in the same poll as TX enable. */
    } else if (!link && (tctl & TCTL_EN)) {
        reg_write(dev, REG_TCTL, tctl & ~TCTL_EN);
        return 0;
    }
    unsigned received = 0;
    for (unsigned done = 0; done < E1000_RING_COUNT; done++) {
        volatile e1000_rx_desc_t *desc = &dev->rx_ring[dev->rx_next];
        if (!(desc->status & DESC_DD))
            break;
        received++;
        uint16_t length = desc->length;
        uint8_t status = desc->status;
        uint8_t errors = desc->errors;
        uint8_t *frame = easy_phy2linear(dev->rx_pages[dev->rx_next]);
        if (!errors && (status & RX_EOP) && length >= 14 &&
            length <= NET_ETH_FRAME_MAX) {
            net_receive(&dev->netdev, frame, length);
        }
        desc->status = 0;
        desc->errors = 0;
        desc->length = 0;
        clflush_range((void *)desc, sizeof(*desc));
        __atomic_thread_fence(__ATOMIC_RELEASE);
        uint16_t retired = dev->rx_next;
        dev->rx_next = (dev->rx_next + 1) % E1000_RING_COUNT;
        reg_write(dev, REG_RDT, retired);
    }
    return received;
}

int e1000e_probe(uint8_t bus, uint8_t slot, uint8_t function,
                 uint16_t device_id)
{
    uint32_t pci = MAKE_PCIE_ADDR(bus, slot, function, 0);
    uint32_t bar = read_pcie(MAKE_PCIE_ADDR_2(pci, 0x10));
    if (bar == 0xffffffff || (bar & 1) || !(bar & ~15U))
        return -1;
    uint64_t physical = bar & ~15U;
    if ((bar & 6) == 4)
        physical |= (uint64_t)read_pcie(MAKE_PCIE_ADDR_2(pci, 0x14)) << 32;
    e1000e_device_t *dev = kmalloc(sizeof(*dev));
    if (!dev) return -1;
    memset(dev, 0, sizeof(*dev));
    dev->mmio = (volatile uint8_t *)(uintptr_t)io_remap(physical, E1000_MMIO_BYTES);
    if (!dev->mmio) {
        kfree(dev);
        return -1;
    }
    spin_lock_init(&dev->tx_lock);
    uint32_t command = read_pcie(MAKE_PCIE_ADDR_2(pci, STATUS_COMMAND));
    write_pcie(MAKE_PCIE_ADDR_2(pci, STATUS_COMMAND),
               command | PCI_CMD_MEM_SPACE | PCI_CMD_BUS_MASTER);
    if (device_id == 0x1502) {
        if (reset_pch2(dev))
            goto fail;
    } else {
        reg_write(dev, REG_IMC, UINT32_MAX);
        reg_write(dev, REG_RCTL, 0);
        reg_write(dev, REG_TCTL, TCTL_PSP);
        (void)reg_read(dev, REG_STATUS);
        reg_write(dev, REG_CTRL, reg_read(dev, REG_CTRL) | CTRL_RST);
        hpet_udelay(1000);
        for (unsigned i = 0; i < 200 &&
             (reg_read(dev, REG_CTRL) & CTRL_RST); i++)
            hpet_udelay(1000);
        if (reg_read(dev, REG_CTRL) & CTRL_RST)
            goto fail;
    }
    reg_write(dev, REG_IMC, UINT32_MAX);
    uint32_t ctrl_ext = reg_read(dev, REG_CTRL_EXT);
    if (device_id == 0x1502)
        ctrl_ext |= (1U << 22) | CTRL_EXT_PHYPDEN | CTRL_EXT_RO_DIS;
    reg_write(dev, REG_CTRL_EXT, ctrl_ext | CTRL_EXT_DRV_LOAD);
    reg_write(dev, REG_CTRL, reg_read(dev, REG_CTRL) | CTRL_SLU);
    uint32_t ral = reg_read(dev, REG_RAL0);
    uint32_t rah = reg_read(dev, REG_RAH0);
    if (!(rah & 0x80000000U))
        goto fail;
    for (unsigned i = 0; i < 4; i++)
        dev->netdev.mac[i] = (ral >> (i * 8)) & 255;
    dev->netdev.mac[4] = rah & 255;
    dev->netdev.mac[5] = (rah >> 8) & 255;
    if ((dev->netdev.mac[0] & 1) ||
        (ral == 0 && !(rah & 0xffff)))
        goto fail;
    if (allocate_dma(dev))
        goto fail;

    reg_write(dev, REG_RDBAL, (uint32_t)dev->rx_ring_phy);
    reg_write(dev, REG_RDBAH, 0);
    reg_write(dev, REG_RDLEN, E1000_RING_COUNT * sizeof(*dev->rx_ring));
    reg_write(dev, REG_RDH, 0);
    reg_write(dev, REG_RDT, E1000_RING_COUNT - 1);
    reg_write(dev, REG_TDBAL, (uint32_t)dev->tx_ring_phy);
    reg_write(dev, REG_TDBAH, 0);
    reg_write(dev, REG_TDLEN, E1000_RING_COUNT * sizeof(*dev->tx_ring));
    reg_write(dev, REG_TDH, 0);
    reg_write(dev, REG_TDT, 0);
    if (device_id == 0x1502) {
        /* PCH2 needs the MAC TX setup used by Intel's e1000e driver. */
        uint32_t txdctl = 0x0101011fU | (1U << 22);
        reg_write(dev, REG_TXDCTL, txdctl);
        reg_write(dev, REG_TXDCTL1, txdctl);
        reg_write(dev, REG_TARC,
                  reg_read(dev, REG_TARC) | (1U << 10) | (1U << 23) | (1U << 24) |
                  (1U << 26) | (1U << 27));
        reg_write(dev, REG_TARC1,
                  reg_read(dev, REG_TARC1) | (1U << 24) | (1U << 26) |
                  (1U << 28) | (1U << 30));
    }
    reg_write(dev, REG_TIPG,
              device_id == 0x1502 ? 0x00702008 : 0x0060200a);
    /* Preserve chipset-specific reset bits (including RRTHRESH). Linux's
     * e1000e_configure_tx also updates CT/COLD without replacing TCTL. */
    uint32_t tctl = reg_read(dev, REG_TCTL);
    tctl &= ~(TCTL_EN | TCTL_CT_MASK | TCTL_COLD_MASK);
    tctl |= TCTL_PSP | TCTL_RTLC | (15U << 4) | (63U << 12);
    reg_write(dev, REG_TCTL, tctl);
    reg_write(dev, REG_RCTL, RCTL_EN | RCTL_BAM | RCTL_SECRC);
    (void)reg_read(dev, REG_STATUS);

    dev->netdev.context = dev;
    dev->netdev.send = e1000e_send;
    dev->netdev.poll = e1000e_poll;
    dev->netdev.link_up = e1000e_link_up;
    if (net_register_device(&dev->netdev))
        goto fail_dma;
    dev->next = nics;
    nics = dev;
    uint32_t target_cpu = irq_cpu_for_device(IRQ_DEVICE_NET);
    int irq = pci_enable_msi(pci, e1000e_irq, target_cpu);
    if (irq >= 0) {
        (void)reg_read(dev, REG_ICR);
        dev->netdev.irq_driven = 1;
        reg_write(dev, REG_IMS, E1000E_RX_IRQS);
        (void)reg_read(dev, REG_IMS);
        wb_printf("[ E1000E] MSI vector %#x CPU %u, event-driven RX\n",
                  irq, target_cpu);
    } else {
        wb_printf("[ E1000E] MSI unavailable; polling fallback\n");
    }
    wb_printf("[ E1000E] PCI %d:%d.%d device %x link %s\n", bus, slot,
              function, device_id, e1000e_link_up(dev) ? "up" : "down");
    return 0;

fail_dma:
    reg_write(dev, REG_RCTL, 0);
    reg_write(dev, REG_TCTL, 0);
    reg_write(dev, REG_CTRL, reg_read(dev, REG_CTRL) | CTRL_RST);
    hpet_udelay(1000);
fail:
    wb_printf("[ E1000E] PCI %d:%d.%d initialization failed\n",
              bus, slot, function);
    free_dma(dev);
    io_unmap((uintptr_t)dev->mmio, E1000_MMIO_BYTES);
    kfree(dev);
    return -1;
}
