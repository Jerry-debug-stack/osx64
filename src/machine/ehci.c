#include "machine/usb/ehci.h"
#include "machine/usb/config.h"
#include "machine/usb/hub.h"
#include "machine/usb/bot.h"
#include "machine/usb/scan.h"
#include "machine/usb/timeout.h"
#include "machine/pcie/pcie.h"
#include "machine/pcie/pcie_type0.h"
#include "mm/mm.h"
#include "lib/io.h"
#include "lib/string.h"
#include "const.h"
#include "task.h"
#include "lib/timer.h"
#include "fs/block.h"
#include "view/view.h"

#define EHCI_QTD_FATAL (EHCI_QTD_HALTED | EHCI_QTD_DATABUFFERERR | \
                        EHCI_QTD_BABBLE | EHCI_QTD_XACTERR)
/* Bounds the contiguous qTD chain even for a full-speed TT child. */
#define EHCI_RW_CHUNK_BYTES (128 * 512)
_Static_assert(sizeof(ehci_request_t) <= 4096,
               "EHCI request and BOT status fit in one DMA32 page");

static ehci_request_t *ehci_alloc_request(void)
{
    uint64_t phy = alloc_n_pages_4k_dma32(1);
    return phy ? easy_phy2linear(phy) : NULL;
}

static void ehci_free_request(ehci_request_t *req)
{
    free_n_pages_4k(1, (uint64_t)easy_linear2phy(req));
}

static void ehci_copy_data(uint64_t va, uint64_t cr3, void *data,
                           uint32_t length, bool to_buffer)
{
    uint8_t *bytes = data;
    while (length) {
        uint64_t pa = mem_linear2phy_get(va, cr3);
        uint32_t part = 4096 - (pa & 0xfff);
        if (part > length) part = length;
        void *mapped = easy_phy2linear(pa);
        if (to_buffer) memcpy(mapped, bytes, part);
        else memcpy(bytes, mapped, part);
        va += part;
        bytes += part;
        length -= part;
    }
}

static bool ehci_data_uses_high_memory(uint64_t va, uint64_t cr3,
                                       uint32_t length)
{
    while (length) {
        uint64_t pa = mem_linear2phy_get(va, cr3);
        uint32_t part = 4096 - (pa & 0xfff);
        if (part > length) part = length;
        if (pa > UINT32_MAX - (part - 1)) return true;
        va += part;
        length -= part;
    }
    return false;
}

/* Only after the request's ASE/ASS or HCHalted DMA barrier. */
static void ehci_release_request_dma(ehci_request_t *req, bool copy_back)
{
    if (req->type == EHCI_REQ_CONTROL && req->control.dma_phy) {
        void *dma = easy_phy2linear(req->control.dma_phy);
        if (copy_back && req->control.dir && req->control.actual_length) {
            clflush_range(dma, req->control.actual_length);
            memcpy(req->control.data, dma, req->control.actual_length);
        }
        free_n_pages_4k(1, req->control.dma_phy);
        req->control.dma_phy = 0;
    }
    if (req->type == EHCI_REQ_BULK && req->bulk.dma_phy) {
        void *dma = easy_phy2linear(req->bulk.dma_phy);
        if (copy_back && !req->bulk.write &&
            req->bulk.data_accounted && req->bulk.data_actual_bytes) {
            clflush_range(dma, req->bulk.data_actual_bytes);
            ehci_copy_data((uint64_t)req->bulk.buffer, req->bulk.cr3,
                           dma, req->bulk.data_actual_bytes, true);
        }
        free_n_pages_4k(req->bulk.dma_pages, req->bulk.dma_phy);
        req->bulk.dma_phy = 0;
    }
}

extern uint64_t *vir_ptable4;

static list_head_t ehci_controllers = LIST_HEAD_INIT(ehci_controllers);

/* BOT I/O can report a TT failure while the topology worker scans a Hub. */
static void ehci_mark_hub_uncertain(struct ehci_device *hub)
{
    __atomic_store_n(&hub->hub_status_uncertain, true, __ATOMIC_RELEASE);
}

static bool ehci_hub_uncertain(const struct ehci_device *hub)
{
    return __atomic_load_n(&hub->hub_status_uncertain, __ATOMIC_ACQUIRE);
}

static void ehci_mark_tt_faulted(struct ehci_device *hub)
{
    __atomic_store_n(&hub->tt_faulted, true, __ATOMIC_RELEASE);
    ehci_mark_hub_uncertain(hub);
}

static bool ehci_tt_faulted(const struct ehci_device *hub)
{
    return __atomic_load_n(&hub->tt_faulted, __ATOMIC_ACQUIRE);
}

/* Address zero is serialized by the topology scanner. A nonzero address is
 * reusable only after the old device can no longer answer on its port. */
static uint8_t ehci_reserve_address(struct ehci_controller *hc)
{
    spin_lock(&hc->lock);
    if (!hc->failed) {
        for (uint8_t address = 1; address <= 127; address++) {
            if (!hc->address_used[address]) {
                hc->address_used[address] = 1;
                hc->blocked_addresses[address] = 0;
                spin_unlock(&hc->lock);
                return address;
            }
        }
    }
    spin_unlock(&hc->lock);
    return 0;
}

static void ehci_release_failed_address(struct ehci_controller *hc,
                                        uint8_t *failed)
{
    uint8_t address = *failed;
    if (!address) return;
    spin_lock(&hc->lock);
    hc->address_used[address] = 0;
    spin_unlock(&hc->lock);
    *failed = 0;
}

static void ehci_note_failed_address(uint8_t *failed, uint8_t address)
{
    /* Earlier failures may also still be live if reset did not complete. */
    *failed = address;
}

static void ehci_release_retired_addresses(struct ehci_controller *hc,
                                            uint8_t *retired)
{
    spin_lock(&hc->lock);
    for (uint8_t address = 1; address <= 127; address++) {
        uint8_t mask = 1u << (address % 8);
        if (!(retired[address / 8] & mask)) continue;
        hc->blocked_addresses[address] = 1;
        hc->address_used[address] = 0;
        retired[address / 8] &= ~mask;
    }
    spin_unlock(&hc->lock);
}

static uint8_t ehci_request_address(const ehci_request_t *req)
{
    return req->type == EHCI_REQ_CONTROL ?
           (req->dev ? req->dev->address : 0) : req->dev->address;
}

/* Rejected requests never enter the queue; the caller still owns them. */
static int ehci_enqueue_request(struct ehci_controller *hc,
                                ehci_request_t *req)
{
    uint8_t address = ehci_request_address(req);
    spin_lock(&hc->lock);
    if (hc->failed || (address && hc->blocked_addresses[address])) {
        spin_unlock(&hc->lock);
        return -1;
    }
    spin_lock(&req->wq.lock);
    list_add_tail(&req->list, &hc->req_queue);
    spin_unlock(&hc->lock);
    return 0;
}

/* A completed request may also be retiring: its result must become an error
 * if the device disappeared before the hardware release barrier completed. */
void ehci_cancel_address(struct ehci_controller *hc, uint8_t address)
{
    if (!address || address > 127) return;
    spin_lock(&hc->lock);
    hc->blocked_addresses[address] = 1;
    list_head_t *pos, *next;
    list_for_each_safe(pos, next, &hc->req_queue) {
        ehci_request_t *req = container_of(pos, ehci_request_t, list);
        if (ehci_request_address(req) != address) continue;
        list_del_init(pos);
        req->status = -1;
        req->error_token = 0;
        req->finished = 1;
        wake_up_all(&req->wq);
    }
    if (hc->active_req &&
        ehci_request_address(hc->active_req) == address) {
        ehci_request_t *req = hc->active_req;
        hc->active_req = NULL;
        req->status = -1;
        req->error_token = 0;
        hc->retiring_req = req;
        hc->retire_started_ticks = hpet_time_ns();
    }
    if (hc->retiring_req &&
        ehci_request_address(hc->retiring_req) == address) {
        hc->retiring_req->status = -1;
        hc->retiring_req->error_token = 0;
    }
    spin_unlock(&hc->lock);
}

static int ehci_submit_control_request(struct ehci_controller *hc, struct ehci_device *dev,const uint8_t *setup, void *data, int len, int dir);
static int ehci_submit_control_request_detail(struct ehci_controller *hc,
                                                struct ehci_device *dev,
                                                const uint8_t *setup,
                                                void *data, int len, int dir,
                                                uint32_t *error_token);
static int ehci_submit_scsi_command(struct ehci_device *dev, uint8_t *cdb, int cdb_len,void *data, int data_len, int dir,ehci_request_t **tmp);
static int ehci_cache_command(void *context, const uint8_t *cdb,
                               uint8_t cdb_length, void *data,
                               uint16_t data_length, int data_in)
{
    return ehci_submit_scsi_command(context, (uint8_t *)cdb, cdb_length,
                                     data, data_length, data_in,
                                     NULL);
}
static int ehci_submit_rw_request(struct ehci_device *dev, int write, uint64_t lba, uint32_t count, void *buffer);

static int ehci_map_data_packet(struct ehci_qtd *qtd, uint64_t va,
                                uint32_t length, uint64_t cr3,
                                uint64_t *first_pa, uint64_t *next_pa)
{
    if (!qtd || !va || !length || !first_pa || !next_pa) return -1;
    *first_pa = mem_linear2phy_get(va, cr3);
    uint32_t first_len = 4096 - (*first_pa & 0xfff);
    if (first_len > length) first_len = length;
    if (*first_pa > UINT32_MAX) return -1;
    *next_pa = 0;
    if (first_len < length) {
        *next_pa = mem_linear2phy_get(va + first_len, cr3);
        if (*next_pa > UINT32_MAX) return -1;
    }
    qtd->buffer[0] = (uint32_t)*first_pa;
    qtd->buffer[1] = 0;
    if (*next_pa)
        qtd->buffer[1] = (uint32_t)(*next_pa & ~0xfffULL);
    return first_len;
}

/* Control buffers are virtually contiguous but need one pointer per physical page. */
static int ehci_map_control_buffer(struct ehci_qtd *qtd, uint64_t va,
                                   uint32_t length, uint64_t cr3)
{
    if (!qtd || !va || !length || length > 0x7fff) return -1;
    uint64_t pa = mem_linear2phy_get(va, cr3);
    if (pa > UINT32_MAX) return -1;
    uint32_t first = 4096 - (pa & 0xfff);
    uint32_t pages = 1 + (length > first ?
                          (length - first + 4095) / 4096 : 0);
    if (pages > 5) return -1;
    qtd->buffer[0] = (uint32_t)pa;
    for (uint32_t i = 1; i < pages; i++) {
        uint64_t next_va = (va & ~0xfffULL) + (uint64_t)i * 4096;
        uint64_t next_pa = mem_linear2phy_get(next_va, cr3);
        if (next_pa > UINT32_MAX) return -1;
        qtd->buffer[i] = (uint32_t)(next_pa & ~0xfffULL);
    }
    for (uint32_t i = pages; i < 5; i++) qtd->buffer[i] = 0;
    return 0;
}

static inline uint32_t ehci_read32(struct ehci_controller *hc, uint32_t reg) {
    return *(volatile uint32_t*)(hc->reg_base + reg);
}
static inline void ehci_write32(struct ehci_controller *hc, uint32_t reg, uint32_t val) {
    *(volatile uint32_t *)(hc->reg_base + reg) = val;
    (void)*(volatile uint32_t *)(hc->reg_base + reg);
}

#define EHCI_PORT_CHANGE_BITS (EHCI_PORTSC_CSC | EHCI_PORTSC_PEC | EHCI_PORTSC_OCC)

/* PORTSC change bits are write-one-to-clear; preserve them during control
 * writes unless the caller explicitly acknowledges an observed change. */
static void ehci_port_control_write(struct ehci_controller *hc,
                                    uint32_t reg, uint32_t value)
{
    ehci_write32(hc, reg, value & ~EHCI_PORT_CHANGE_BITS);
}

static void ehci_ack_port_change(struct ehci_controller *hc,
                                  uint32_t reg, uint32_t observed)
{
    uint32_t current = ehci_read32(hc, reg);
    ehci_write32(hc, reg,
                 current & ~(EHCI_PORT_CHANGE_BITS & ~observed));
}

/* USB 2.0 high-speed bInterval is 2^(bInterval-1) microframes. */
int ehci_interrupt_interval(uint8_t b_interval,
                            uint16_t *period_frames, uint8_t *s_mask)
{
    if (!period_frames || !s_mask || b_interval < 1 || b_interval > 16)
        return -1;
    if (b_interval < 4) {
        *period_frames = 1;
        *s_mask = b_interval == 1 ? 0xff :
                  b_interval == 2 ? 0x55 : 0x11;
    } else {
        *period_frames = 1u << (b_interval - 4);
        *s_mask = 0x01;
    }
    return 0;
}

static uint64_t ehci_interrupt_poll_timeout(uint16_t period_frames)
{
    uint64_t ticks = 2ULL * period_frames * 1000000000ULL / 1000;
    return ticks < 1000000000ULL / 10 ? 1000000000ULL / 10 : ticks;
}

/* EHCI 1.0 §4.6, §4.10.7: all entries share a phase-zero tree. Longer
 * intervals precede shorter ones; every frame starts at its longest due QH.
 * Caller must hold periodic_lock and have confirmed PSS=0 (or not started). */
static int ehci_rebuild_periodic_list(struct ehci_controller *hc)
{
    uint32_t first[11] = {0};
    list_head_t *pos;
    list_for_each(pos, &hc->periodic_qhs) {
        ehci_periodic_qh_t *entry = container_of(pos, ehci_periodic_qh_t,
                                                 list);
        uint16_t period = entry->period_frames;
        if (!entry->qh || entry->phy > UINT32_MAX ||
            (entry->phy & 0x1f) || !period || period > 1024 ||
            (period & (period - 1)))
            return -1;
    }

    uint32_t next = EHCI_PTR_TERM;
    for (uint16_t period = 1; period <= 1024; period <<= 1) {
        for (pos = hc->periodic_qhs.prev;
             pos != &hc->periodic_qhs; pos = pos->prev) {
            ehci_periodic_qh_t *entry = container_of(pos, ehci_periodic_qh_t,
                                                     list);
            if (entry->period_frames != period) continue;
            entry->qh->horiz_link = next;
            clflush(entry->qh);
            next = (uint32_t)entry->phy | EHCI_PTR_TYPE_QH;
            first[__builtin_ctz(period)] = next;
        }
    }

    for (int frame = 0; frame < 1024; frame++) {
        uint32_t head = EHCI_PTR_TERM;
        for (int power = 10; power >= 0; power--) {
            if ((frame & ((1 << power) - 1)) == 0 && first[power]) {
                head = first[power];
                break;
            }
        }
        hc->periodic_frame_list[frame] = head;
    }
    clflush_range(hc->periodic_frame_list, 4096);
    return 0;
}

/* EHCI 1.0 §3.1: PERIODICLISTBASE points to a 4 KiB-aligned 1024-entry
 * frame list. The T bit makes every entry safely empty until a QH is linked. */
static int ehci_prepare_periodic_list(struct ehci_controller *hc, uint64_t phy)
{
    if (!hc->periodic_frame_list || (phy & 0xfff) || phy > UINT32_MAX)
        return -1;
    if (ehci_rebuild_periodic_list(hc) != 0) return -1;
    hc->periodic_frame_list_phy = phy;
    return 0;
}

static struct ehci_controller *ehci_alloc_controller(uint8_t bus, uint8_t dev, uint8_t func) {
    struct ehci_controller *hc = NULL;
    uintptr_t pcie_addr = MAKE_PCIE_ADDR(bus, dev, func, 0);
    uint32_t bar0, bar1 = 0;
    uint64_t phys_base;
    uintptr_t reg_base;
    uint32_t hcsparams;
    int port_num;
    void *page;
    uint64_t page_phys;

    bar0 = read_pcie(MAKE_PCIE_ADDR_1(pcie_addr, 0, BAR0));
    if (bar0 & 1) {
        return NULL;
    }

    int bar_type = (bar0 >> 1) & 0x3;
    if (bar_type == 0x2) {
        bar1 = read_pcie(MAKE_PCIE_ADDR_1(pcie_addr, 0, BAR1));
        phys_base = ((uint64_t)bar1 << 32) | (bar0 & ~0xF);
    } else {
        phys_base = bar0 & ~0xF;
    }

    reg_base = (uintptr_t)io_remap(phys_base, 0x1000);
    if (!reg_base) {
        return NULL;
    }

    hcsparams = *(volatile uint32_t*)(reg_base + EHCI_HCSPARAMS);
    port_num = hcsparams & 0xF;
    if (port_num == 0) {
        io_unmap(reg_base,0x1000);
        return NULL;
    }

    size_t controller_bytes = sizeof(*hc) + sizeof(hc->ports[0]) * port_num;
    hc = kmalloc(controller_bytes);
    if (!hc) {
        io_unmap(reg_base,0x1000);
        return NULL;
    }
    memset(hc, 0, controller_bytes);

    hc->bus = bus;
    hc->dev = dev;
    hc->func = func;
    hc->reg_base = reg_base;
    hc->cap_length = *(volatile uint8_t *)(reg_base + EHCI_CAPLENGTH);
    hc->port_num = port_num;
    hc->companion_count = (hcsparams >> 12) & 0xf;
    INIT_LIST_HEAD(&hc->periodic_qhs);
    mutex_init(&hc->periodic_lock);
    mutex_init(&hc->tt_lock);

    uint16_t cmd = read_pcie(MAKE_PCIE_ADDR_1(pcie_addr, 0, STATUS_COMMAND));
    cmd |= PCI_CMD_BUS_MASTER | PCI_CMD_MEM_SPACE;
    write_pcie(MAKE_PCIE_ADDR_1(pcie_addr, 0, STATUS_COMMAND), cmd);

    page_phys = alloc_n_pages_4k_dma32(1);
    page = page_phys ? easy_phy2linear(page_phys) : NULL;
    if (!page) {
        io_unmap(reg_base,0x1000);
        kfree(hc);
        return NULL;
    }

    hc->async_dummy_qh = (struct ehci_qh *)page;
    hc->async_dummy_qh_phy = page_phys;

    uint64_t periodic_phy = alloc_n_pages_4k_dma32(1);
    void *periodic_page = periodic_phy ? easy_phy2linear(periodic_phy) : NULL;
    if (!periodic_page) {
        free_n_pages_4k(1, page_phys);
        io_unmap(reg_base, 0x1000);
        kfree(hc);
        return NULL;
    }
    hc->periodic_frame_list = periodic_page;
    if (ehci_prepare_periodic_list(hc, periodic_phy) != 0) {
        free_n_pages_4k(1, periodic_phy);
        free_n_pages_4k(1, page_phys);
        io_unmap(reg_base, 0x1000);
        kfree(hc);
        return NULL;
    }

    spin_lock_init(&hc->lock);
    mutex_init(&hc->qh_reclaim_lock);
    INIT_LIST_HEAD(&hc->req_queue);
    INIT_LIST_HEAD(&hc->ehci_controller_list);
    hc->active_req = NULL;
    atomic_set(&hc->next_tag, 0);

    return hc;
}

#define USBLEGSUP_BIOS_OWNED   (1 << 16)   // BIOS 拥有信号量
#define USBLEGSUP_HC_OWNED      (1 << 24)   // 主机控制器拥有信号量
#define EHCI_LEGACY_CAP_ID       1
#define EHCI_BIOS_HANDOFF_MS     1000
#define EHCI_START_TIMEOUT_MS    100
#define EHCI_PERIODIC_TIMEOUT_MS 100

static int ehci_take_control_from_bios(struct ehci_controller *hc) {
    uint8_t cap = (ehci_read32(hc, EHCI_HCCPARAMS) >> 8) & 0xff;
    uint32_t pci_base = MAKE_PCIE_ADDR(hc->bus, hc->dev, hc->func, 0);

    /* EECP is a PCI configuration offset, not a fixed 0x80 register. */
    for (int i = 0; cap && i < 48; i++) {
        if (cap < 0x40 || cap > 0xf8 || (cap & 3)) return -1;
        uint32_t addr = pci_base | cap;
        uint32_t legsup = read_pcie(addr);
        uint8_t next = (legsup >> 8) & 0xff;

        if ((legsup & 0xff) == EHCI_LEGACY_CAP_ID) {
            if (!(legsup & USBLEGSUP_HC_OWNED)) {
                write_pcie_byte(addr + 3, 1);
            }
            for (int ms = 0; ms < EHCI_BIOS_HANDOFF_MS; ms++) {
                legsup = read_pcie(addr);
                if ((legsup & USBLEGSUP_HC_OWNED) &&
                    !(legsup & USBLEGSUP_BIOS_OWNED)) {
                    /* Disable SMI enables and clear the writable event status bits. */
                    write_pcie(addr + 4, 0xe0000000);
                    return 0;
                }
                mdelay(1);
            }
            wb_printf("[ EHCI  ] %d:%d:%d BIOS handoff timeout USBLEGSUP %#x\n",
                      hc->bus, hc->dev, hc->func, legsup);
            return -1;
        }
        cap = next;
    }
    return cap ? -1 : 0;
}

static int ehci_wait_running(struct ehci_controller *hc, uint32_t op_base) {
    for (int ms = 0; ms < EHCI_START_TIMEOUT_MS; ms++) {
        uint32_t status = ehci_read32(hc, op_base + EHCI_USBSTS);
        if (status & EHCI_STS_SYSERR) return -1;
        if (!(status & EHCI_STS_HALTED)) return 0;
        mdelay(1);
    }
    return -1;
}

/* EHCI 1.0 §4.6: PSE may be changed only after the previous PSE/PSS
 * transition has completed. A stopped schedule is the DMA barrier for
 * modifying periodic frame links and freeing their QHs/qTDs. */
static int ehci_set_periodic_schedule(struct ehci_controller *hc,
                                      uint32_t op_base, int enable)
{
    uint32_t cmd = ehci_read32(hc, op_base + EHCI_USBCMD);
    uint32_t status = ehci_read32(hc, op_base + EHCI_USBSTS);
    if ((status & (EHCI_STS_SYSERR | EHCI_STS_HALTED)) ||
        !!(cmd & EHCI_CMD_PSE) != !!(status & EHCI_STS_PSS))
        return -1;

    if (!!(cmd & EHCI_CMD_PSE) != !!enable)
        ehci_write32(hc, op_base + EHCI_USBCMD,
                     enable ? cmd | EHCI_CMD_PSE : cmd & ~EHCI_CMD_PSE);

    for (int ms = 0; ms < EHCI_PERIODIC_TIMEOUT_MS; ms++) {
        status = ehci_read32(hc, op_base + EHCI_USBSTS);
        if (status & (EHCI_STS_SYSERR | EHCI_STS_HALTED)) return -1;
        if (!!(status & EHCI_STS_PSS) == !!enable) return 0;
        mdelay(1);
    }
    return -1;
}

static int ehci_stop_after_failed_start(struct ehci_controller *hc, uint32_t op_base) {
    uint32_t cmd = ehci_read32(hc, op_base + EHCI_USBCMD);
    uint32_t status = ehci_read32(hc, op_base + EHCI_USBSTS);
    /* A timed-out enable may leave PSE != PSS. Stop the controller without
     * violating the PSE transition rule; HCHalted then fences both lists. */
    if (!!(cmd & EHCI_CMD_PSE) == !!(status & EHCI_STS_PSS))
        cmd &= ~EHCI_CMD_PSE;
    ehci_write32(hc, op_base + EHCI_USBCMD,
                 cmd & ~(EHCI_CMD_RUN | EHCI_CMD_ASE));
    for (int ms = 0; ms < EHCI_START_TIMEOUT_MS; ms++) {
        if (ehci_read32(hc, op_base + EHCI_USBSTS) & EHCI_STS_HALTED)
            return 0;
        mdelay(1);
    }
    return -1;
}

static int ehci_hw_init(struct ehci_controller *hc) {
    uint32_t op_base = hc->cap_length;  // 操作寄存器基址
    uint32_t cmd;
    int timeout;

    if (ehci_take_control_from_bios(hc) != 0) return -1;
    /* 关中断 */
    ehci_write32(hc, op_base + EHCI_USBINTR, 0);
    ehci_write32(hc, op_base + EHCI_USBSTS, 0x3f);

    ehci_write32(hc, op_base + EHCI_CONFIGFLAG, 0);
    mdelay(1);

    // 1. 复位主机控制器
    cmd = ehci_read32(hc,op_base + EHCI_USBCMD);
    cmd |= EHCI_CMD_HCRESET;
    cmd &= 0xf;
    ehci_write32(hc,op_base + EHCI_USBCMD,cmd);
    // 等待复位完成（HCRESET 位自动清零）
    timeout = 10000;
    while ((ehci_read32(hc,op_base + EHCI_USBCMD) & EHCI_CMD_HCRESET) && timeout--) {
        mdelay(1);
    }
    if (timeout <= 0) {
        wb_printf("[ EHCI  ] %d:%d:%d reset timeout USBCMD %#x\n",
                  hc->bus, hc->dev, hc->func,
                  ehci_read32(hc, op_base + EHCI_USBCMD));
        return -1;
    }

    // 复位后需要延迟（规范建议至少 10ms）
    mdelay(10);

    ehci_write32(hc, hc->cap_length + EHCI_CTRLDSSEGMENT, 0);

    memset(hc->async_dummy_qh, 0, 64);
    hc->async_dummy_qh->horiz_link = hc->async_dummy_qh_phy | EHCI_PTR_TYPE_QH;
    hc->async_dummy_qh->next_qtd = hc->async_dummy_qh->alt_qtd = EHCI_PTR_TERM;
    hc->async_dummy_qh->current_qtd = 0;
    hc->async_dummy_qh->ep_char = EHCI_EPCHAR_HEAD;
    clflush(hc->async_dummy_qh);

    ehci_write32(hc,op_base + EHCI_ASYNCLISTADDR,hc->async_dummy_qh_phy);
    /* Empty terminated frame list is safe to traverse until QHs are linked. */
    ehci_write32(hc,op_base + EHCI_PERIODICLISTBASE,
                 (uint32_t)hc->periodic_frame_list_phy);

    cmd = ehci_read32(hc,op_base + EHCI_USBCMD);
    cmd |= EHCI_CMD_RUN | EHCI_CMD_ASE;
    cmd &= ~EHCI_CMD_PSE;
    cmd &= ~EHCI_CMD_INT_THRESH_MASK;
    ehci_write32(hc,op_base + EHCI_USBCMD,cmd);

    if (ehci_wait_running(hc, op_base) != 0) {
        wb_printf("[ EHCI  ] %d:%d:%d start failed USBSTS %#x\n",
                  hc->bus, hc->dev, hc->func,
                  ehci_read32(hc, op_base + EHCI_USBSTS));
        return ehci_stop_after_failed_start(hc, op_base) == 0 ? -1 : -2;
    }

    if (ehci_set_periodic_schedule(hc, op_base, 1) != 0) {
        wb_printf("[ EHCI  ] %d:%d:%d periodic schedule failed USBSTS %#x\n",
                  hc->bus, hc->dev, hc->func,
                  ehci_read32(hc, op_base + EHCI_USBSTS));
        return ehci_stop_after_failed_start(hc, op_base) == 0 ? -1 : -2;
    }

    ehci_write32(hc,op_base + EHCI_CONFIGFLAG,EHCI_CFG_FLAG);
    for (int i = 0; i < hc->port_num; i++) {
        uint32_t portsc = ehci_read32(hc,op_base + EHCI_PORTSC + i * 4);
        if (!(portsc & EHCI_PORTSC_PP)) {
            portsc |= EHCI_PORTSC_PP;
            ehci_port_control_write(hc, op_base + EHCI_PORTSC + i * 4,
                                    portsc);
        }
    }

    return 0;
}

int init_ehci_controller(uint8_t bus, uint8_t dev, uint8_t func) {
    struct ehci_controller *hc = ehci_alloc_controller(bus, dev, func);
    if (!hc) {
        wb_printf("[ EHCI  ] %d:%d:%d controller allocation failed\n",
                  bus, dev, func);
        return -1;
    }

    int ret = ehci_hw_init(hc);
    if (ret != 0) {
        if (ret == -2) {
            /* A controller that did not halt may still fetch either schedule. */
            wb_printf("[ EHCI  ] failed to stop controller; retaining DMA pages\n");
            return -1;
        }
        free_n_pages_4k(1, hc->async_dummy_qh_phy);
        free_n_pages_4k(1, hc->periodic_frame_list_phy);
        io_unmap(hc->reg_base, 0x1000);
        kfree(hc);
        wb_printf("[ EHCI  ] %d:%d:%d hardware initialization failed\n",
                  bus, dev, func);
        return -1;
    }

    list_add_tail(&hc->ehci_controller_list,&ehci_controllers);
    return 0;
}

static int ehci_handoff_port(struct ehci_controller *hc,
                             uint32_t reg, uint32_t status)
{
    if (!hc->companion_count) {
        wb_printf("[ EHCI  ] full/low-speed port has no companion\n");
        return -1;
    }
    ehci_port_control_write(hc, reg, status | EHCI_PORTSC_OWNER);
    return (ehci_read32(hc, reg) & EHCI_PORTSC_OWNER) ? 1 : -1;
}

/* 0: high-speed ready, 1: companion owns the port, -1: unavailable/error. */
static int ehci_port_reset(struct ehci_controller *hc, int port) {
    if (port < 0 || port >= hc->port_num)
        return -1;

    uint32_t op_base = hc->cap_length;  // 操作寄存器偏移
    uint32_t portsc_addr = op_base + EHCI_PORTSC + port * 4;
    uint32_t portsc;
    portsc = ehci_read32(hc, portsc_addr);
    if (!(portsc & EHCI_PORTSC_CCS) || (portsc & EHCI_PORTSC_OWNER)) {
        return -1;
    }
    if (!(portsc & EHCI_PORTSC_PE) &&
        (portsc & EHCI_PORTSC_LINESTATE_MASK) == EHCI_PORTSC_LINESTATE_K)
        return ehci_handoff_port(hc, portsc_addr, portsc);

    ehci_port_control_write(hc, portsc_addr,
                            (portsc & ~EHCI_PORTSC_PE) | EHCI_PORTSC_PR);
    mdelay(50);
    portsc = ehci_read32(hc, portsc_addr);
    ehci_port_control_write(hc, portsc_addr, portsc & ~EHCI_PORTSC_PR);

    int disabled_after_reset = 0;
    for (int timeout = 0; timeout < 20; timeout++) {
        portsc = ehci_read32(hc, portsc_addr);
        if (!(portsc & EHCI_PORTSC_CCS)) return -1;
        if (!(portsc & EHCI_PORTSC_PR)) {
            if (portsc & EHCI_PORTSC_PE) {
                mdelay(10); /* USB reset recovery before address-zero traffic. */
                return 0;
            }
            /* The controller may need up to 2 ms to enable a high-speed
             * device after PR clears. Do not hand it off prematurely. */
            if (++disabled_after_reset >= 3)
                return ehci_handoff_port(hc, portsc_addr, portsc);
        }
        mdelay(1);
    }
    return -1;
}

/* CTRLDSSEGMENT=0, so every QH linked by this driver must be addressable
 * through a 32-bit link. Zero the full hardware QH and its cacheline tail. */
static struct ehci_qh *ehci_alloc_qh_page(uint64_t *phy)
{
    uint64_t page_phys = alloc_n_pages_4k_dma32(1);
    if (!page_phys) return NULL;
    void *page = easy_phy2linear(page_phys);
    memset(page, 0, 128);
    *phy = page_phys;
    return page;
}

static void ehci_free_qh_page(struct ehci_qh *qh)
{
    free_n_pages_4k(1, (uint64_t)easy_linear2phy(qh));
}

/* Caller must have stopped the schedule that could fetch this QH. */
static void ehci_reset_qh_overlay(struct ehci_qh *qh)
{
    qh->current_qtd = 0;
    qh->next_qtd = qh->alt_qtd = EHCI_PTR_TERM;
    qh->token = 0;
    for (int i = 0; i < 5; i++) {
        qh->buffer[i] = 0;
        qh->buffer_hi[i] = 0;
    }
    clflush_range(qh, 128);
}

/* A failed schedule transition makes the controller unusable. The worker
 * observes HCHalted and retires async requests; if halt cannot be confirmed,
 * linked periodic pages must remain allocated for the lifetime of the HC. */
static int ehci_periodic_fail(struct ehci_controller *hc)
{
    spin_lock(&hc->lock);
    hc->failed = 1;
    spin_unlock(&hc->lock);
    return ehci_stop_after_failed_start(hc, hc->cap_length);
}

/* Only after PSS=0 or HCHalted: hardware can no longer touch either page. */
static void ehci_periodic_release_pending(ehci_periodic_qh_t *entry)
{
    if (!entry->pending_qtd_phy) return;
    ehci_reset_qh_overlay(entry->qh);
    free_n_pages_4k(1, entry->pending_qtd_phy);
    free_n_pages_4k(1, entry->pending_data_phy);
    entry->pending_qtd_phy = entry->pending_data_phy = 0;
    entry->pending_started_ticks = 0;
    entry->pending_length = 0;
}

int ehci_periodic_qh_add(struct ehci_controller *hc,
                          uint8_t address, uint8_t endpoint,
                          uint16_t max_packet, uint8_t b_interval,
                          ehci_periodic_qh_t **out)
{
    uint16_t period;
    uint8_t s_mask;
    if (!out) return -1;
    *out = NULL;
    if (!hc || !address || address > 127 || !endpoint || endpoint > 15 ||
        !max_packet || max_packet > 1024 ||
        ehci_interrupt_interval(b_interval, &period, &s_mask) != 0)
        return -1;

    uint64_t phy;
    struct ehci_qh *qh = ehci_alloc_qh_page(&phy);
    if (!qh) return -1;
    ehci_periodic_qh_t *entry = kmalloc(sizeof(*entry));
    if (!entry) {
        ehci_free_qh_page(qh);
        return -1;
    }
    memset(entry, 0, sizeof(*entry));
    INIT_LIST_HEAD(&entry->list);
    entry->hc = hc;
    entry->qh = qh;
    entry->phy = phy;
    entry->period_frames = period > 1024 ? 1024 : period;
    entry->interval_frames = period;
    entry->max_packet = max_packet;
    mutex_init(&entry->request_lock);
    qh->horiz_link = EHCI_PTR_TERM;
    qh->ep_char = address | ((uint32_t)endpoint << 8) |
                  EHCI_EPCHAR_EPS_HIGH | EHCI_EPCHAR_DTC |
                  ((uint32_t)max_packet << 16);
    qh->ep_cap = (1u << 30) | s_mask; /* one transaction per microframe */
    qh->next_qtd = qh->alt_qtd = EHCI_PTR_TERM;
    clflush_range(qh, 128);

    mutex_lock(&hc->periodic_lock);
    if (hc->failed) goto fail_unlinked;
    if (ehci_set_periodic_schedule(hc, hc->cap_length, 0) != 0) {
        ehci_periodic_fail(hc);
        goto fail_unlinked;
    }

    list_add_tail(&entry->list, &hc->periodic_qhs);
    if (ehci_rebuild_periodic_list(hc) != 0) {
        list_del_init(&entry->list);
        /* Existing entries were not modified by validation failure. */
        if (ehci_rebuild_periodic_list(hc) != 0 ||
            ehci_set_periodic_schedule(hc, hc->cap_length, 1) != 0)
            ehci_periodic_fail(hc);
        goto fail_unlinked;
    }
    if (ehci_set_periodic_schedule(hc, hc->cap_length, 1) != 0) {
        if (ehci_periodic_fail(hc) == 0) {
            list_del_init(&entry->list);
            if (ehci_rebuild_periodic_list(hc) != 0) {
                /* Keep the old frame links' QH alive even though halted. */
                list_add_tail(&entry->list, &hc->periodic_qhs);
                *out = entry;
                mutex_unlock(&hc->periodic_lock);
                return -1;
            }
            goto fail_unlinked;
        }
        /* The HC may still fetch this QH. Retain both the QH and its node. */
        *out = entry;
        mutex_unlock(&hc->periodic_lock);
        return -1;
    }
    mutex_unlock(&hc->periodic_lock);
    *out = entry;
    return 0;

fail_unlinked:
    mutex_unlock(&hc->periodic_lock);
    ehci_free_qh_page(qh);
    kfree(entry);
    return -1;
}

int ehci_periodic_qh_remove(struct ehci_controller *hc,
                            ehci_periodic_qh_t *entry)
{
    if (!hc || !entry || entry->hc != hc) return -1;
    mutex_lock(&entry->request_lock);
    mutex_lock(&hc->periodic_lock);
    if (list_empty(&entry->list)) {
        mutex_unlock(&hc->periodic_lock);
        mutex_unlock(&entry->request_lock);
        return -1;
    }

    uint32_t status = ehci_read32(hc, hc->cap_length + EHCI_USBSTS);
    int halted = !!(status & EHCI_STS_HALTED);
    if (halted && !hc->failed) ehci_periodic_fail(hc);
    if (!halted) {
        if (hc->failed ||
            ehci_set_periodic_schedule(hc, hc->cap_length, 0) != 0) {
            halted = ehci_periodic_fail(hc) == 0;
            if (!halted) {
                mutex_unlock(&hc->periodic_lock);
                mutex_unlock(&entry->request_lock);
                return -1;
            }
        }
    }

    list_del_init(&entry->list);
    if (ehci_rebuild_periodic_list(hc) != 0) {
        list_add_tail(&entry->list, &hc->periodic_qhs);
        ehci_periodic_fail(hc);
        mutex_unlock(&hc->periodic_lock);
        mutex_unlock(&entry->request_lock);
        return -1;
    }
    ehci_periodic_release_pending(entry);
    if (!halted && ehci_set_periodic_schedule(hc, hc->cap_length, 1) != 0)
        ehci_periodic_fail(hc);
    mutex_unlock(&hc->periodic_lock);
    mutex_unlock(&entry->request_lock);
    ehci_free_qh_page(entry->qh);
    kfree(entry);
    return 0;
}

/* Link one high-speed interrupt IN qTD; subsequent polls own its completion.
 * The data page stays on entry until a PSS/HCHalted DMA barrier. */
int ehci_interrupt_in_start(ehci_periodic_qh_t *entry, uint16_t length,
                             uint8_t toggle)
{
    if (!entry || !entry->hc || !length ||
        length > entry->max_packet || toggle > 1)
        return -1;

    mutex_lock(&entry->request_lock);
    struct ehci_controller *hc = entry->hc;
    if (hc->failed || entry->pending_qtd_phy || list_empty(&entry->list)) {
        mutex_unlock(&entry->request_lock);
        return -1;
    }
    /* The 1024-frame hardware list can only visit a QH once per second.
     * For longer descriptors, leave its qTD absent until the full requested
     * interval has passed since the last completed/retired transaction. */
    if (entry->interval_frames > 1024 && entry->have_service_time &&
        !usb_hcd_timed_out(entry->last_service_ticks,
                            hpet_time_ns(),
                            (uint64_t)entry->interval_frames * 1000000000ULL / 1000)) {
        mutex_unlock(&entry->request_lock);
        return -2;
    }

    uint64_t qtd_phy = alloc_n_pages_4k_dma32(1);
    if (!qtd_phy) {
        mutex_unlock(&entry->request_lock);
        return -1;
    }
    uint64_t data_phy = alloc_n_pages_4k_dma32(1);
    if (!data_phy) {
        free_n_pages_4k(1, qtd_phy);
        mutex_unlock(&entry->request_lock);
        return -1;
    }

    struct ehci_qtd *qtd = easy_phy2linear(qtd_phy);
    void *dma = easy_phy2linear(data_phy);
    memset(qtd, 0, 64);
    memset(dma, 0, length);
    qtd->next_qtd = qtd->alt_next_qtd = EHCI_PTR_TERM;
    qtd->buffer[0] = (uint32_t)data_phy;
    qtd->token = EHCI_BUILD_TOKEN(length, 0, toggle, EHCI_PID_IN, 3);
    clflush_range(qtd, 64);
    clflush_range(dma, length);

    mutex_lock(&hc->periodic_lock);
    if (hc->failed || list_empty(&entry->list)) {
        mutex_unlock(&hc->periodic_lock);
        free_n_pages_4k(1, data_phy);
        free_n_pages_4k(1, qtd_phy);
        mutex_unlock(&entry->request_lock);
        return -1;
    }
    if (ehci_set_periodic_schedule(hc, hc->cap_length, 0) != 0) {
        ehci_periodic_fail(hc);
        mutex_unlock(&hc->periodic_lock);
        free_n_pages_4k(1, data_phy); /* Neither page was linked yet. */
        free_n_pages_4k(1, qtd_phy);
        mutex_unlock(&entry->request_lock);
        return -1;
    }
    entry->pending_qtd_phy = qtd_phy;
    entry->pending_data_phy = data_phy;
    entry->pending_length = length;
    ehci_reset_qh_overlay(entry->qh);
    entry->qh->next_qtd = (uint32_t)qtd_phy;
    clflush(entry->qh);
    int started = ehci_set_periodic_schedule(hc, hc->cap_length, 1) == 0;
    if (!started) ehci_periodic_fail(hc);
    if (started)
        entry->pending_started_ticks = hpet_time_ns();
    mutex_unlock(&hc->periodic_lock);
    mutex_unlock(&entry->request_lock);
    return started ? 0 : -1;
}

int ehci_interrupt_in_poll(ehci_periodic_qh_t *entry, void *buffer)
{
    if (!entry || !entry->hc || !buffer) return -1;
    mutex_lock(&entry->request_lock);
    if (!entry->pending_qtd_phy) {
        mutex_unlock(&entry->request_lock);
        return -1;
    }
    struct ehci_controller *hc = entry->hc;
    struct ehci_qtd *qtd = easy_phy2linear(entry->pending_qtd_phy);
    void *dma = easy_phy2linear(entry->pending_data_phy);
    uint16_t length = entry->pending_length;
    uint32_t status = ehci_read32(hc, hc->cap_length + EHCI_USBSTS);
    uint32_t token = qtd->token;
    uint32_t overlay = entry->qh->token;
    if (!hc->failed && !(status & (EHCI_STS_SYSERR | EHCI_STS_HALTED)) &&
        (token & EHCI_QTD_ACTIVE) &&
        !(token & EHCI_QTD_FATAL) && !(overlay & EHCI_QTD_FATAL) &&
        !usb_hcd_timed_out(entry->pending_started_ticks,
                            hpet_time_ns(),
                            ehci_interrupt_poll_timeout(entry->period_frames))) {
        mutex_unlock(&entry->request_lock);
        return -3;
    }

    /* A completion may race the timeout; classify only after the PSS fence. */
    int result = -1;
    mutex_lock(&hc->periodic_lock);
    status = ehci_read32(hc, hc->cap_length + EHCI_USBSTS);
    int halted = !!(status & EHCI_STS_HALTED);
    if (halted && !hc->failed) ehci_periodic_fail(hc);
    if (!halted) {
        if (hc->failed ||
            ehci_set_periodic_schedule(hc, hc->cap_length, 0) != 0) {
            halted = ehci_periodic_fail(hc) == 0;
        }
    }
    if (halted || (!hc->failed &&
                   !(ehci_read32(hc, hc->cap_length + EHCI_USBSTS) &
                     EHCI_STS_PSS))) {
        token = qtd->token;
        if (!hc->failed && !(token & EHCI_QTD_FATAL) &&
            !(entry->qh->token & EHCI_QTD_FATAL)) {
            if (token & EHCI_QTD_ACTIVE) {
                result = -2;
            } else {
                uint32_t remaining = (token >> 16) & 0x7fff;
                if (remaining <= length) {
                    result = length - remaining;
                    clflush_range(dma, result);
                    memcpy(buffer, dma, result);
                }
            }
        }
        entry->last_service_ticks = hpet_time_ns();
        entry->have_service_time = true;
        ehci_periodic_release_pending(entry);
        if (!halted && ehci_set_periodic_schedule(hc, hc->cap_length, 1) != 0) {
            ehci_periodic_fail(hc);
            result = -1;
        }
    }
    /* If stop never completed, pending pages remain attached to the QH. */
    mutex_unlock(&hc->periodic_lock);
    mutex_unlock(&entry->request_lock);
    return result;
}

/* Synchronous compatibility entry for clients that can wait. */
int ehci_interrupt_in_once(ehci_periodic_qh_t *entry, void *buffer,
                            uint16_t length, uint8_t toggle)
{
    if (!buffer) return -1;
    int started = ehci_interrupt_in_start(entry, length, toggle);
    if (started != 0) return started;
    for (;;) {
        int result = ehci_interrupt_in_poll(entry, buffer);
        if (result != -3) return result;
        sys_yield();
    }
}

/* EHCI 1.0 §§3.6.2-3.6.3, 4.12.1: async FS/LS QHs identify the TT;
 * their S/C microframe masks remain zero. qTDs supply the data toggles. */
static int ehci_async_endpoint_fields(uint8_t address, uint8_t endpoint,
                                       uint16_t max_packet, uint8_t speed,
                                       uint8_t hub_address, uint8_t hub_port,
                                       uint32_t *characteristics,
                                       uint32_t *capabilities)
{
    if (!characteristics || !capabilities || address > 127 ||
        endpoint > 15 || !max_packet || max_packet > 1024)
        return -1;
    uint32_t eps;
    uint32_t control = 0;
    if (speed == EHCI_SPEED_HIGH) {
        if (hub_address || hub_port) return -1;
        eps = EHCI_EPCHAR_EPS_HIGH;
    } else if (speed == EHCI_SPEED_FULL || speed == EHCI_SPEED_LOW) {
        if (!hub_address || hub_address > 127 || !hub_port ||
            hub_port > USB_HUB_MAX_PORTS ||
            max_packet > (speed == EHCI_SPEED_LOW ? 8 : 64) ||
            (speed == EHCI_SPEED_LOW && endpoint))
            return -1;
        eps = speed == EHCI_SPEED_LOW ? EHCI_EPCHAR_EPS_LOW :
                                        EHCI_EPCHAR_EPS_FULL;
        if (!endpoint) control = EHCI_EPCHAR_CONTROL;
    } else {
        return -1;
    }
    *characteristics = address | ((uint32_t)endpoint << 8) | eps |
                       EHCI_EPCHAR_DTC | control |
                       ((uint32_t)max_packet << 16);
    *capabilities = (1u << 30) | ((uint32_t)hub_address << 16) |
                    ((uint32_t)hub_port << 23);
    return 0;
}

struct ehci_qh *ehci_create_qh(struct ehci_controller *hc, uint8_t dev_addr,
                               uint8_t ep_num, uint16_t max_packet,
                               uint8_t speed, uint8_t hub_address,
                               uint8_t hub_port) {
    uint32_t ep_char0, ep_cap;
    if (ehci_async_endpoint_fields(dev_addr, ep_num, max_packet,
                                   speed, hub_address, hub_port,
                                   &ep_char0, &ep_cap) != 0)
        return NULL;
    uint64_t page_phys;
    struct ehci_qh *qh = ehci_alloc_qh_page(&page_phys);
    if (!qh) return NULL;

    qh->ep_char = ep_char0;
    qh->ep_cap = ep_cap;

    // ---- 垂直链接：指向空闲 qTD ----
    qh->next_qtd = qh->alt_qtd = EHCI_PTR_TERM;
    qh->current_qtd = 0;

    // ---- 插入异步列表（在 dummy QH 之后） ----
    spin_lock(&hc->lock);   // 需要保护链表操作
    struct ehci_qh *dummy_qh = hc->async_dummy_qh;

    // 新 QH 的水平链接指向 dummy 原来指向的下一个 QH
    qh->horiz_link = dummy_qh->horiz_link;
    
    clflush_range(qh, 128);

    uint32_t new_qh_phy = (uint32_t)page_phys;
    dummy_qh->horiz_link = new_qh_phy | EHCI_PTR_TYPE_QH;
    clflush(dummy_qh);

    spin_unlock(&hc->lock);

    // 返回虚拟地址
    return qh;
}

static bool ehci_destroy_qh_checked(struct ehci_controller *hc,
                                    struct ehci_qh *qh) {
    if (!qh || !hc) return false;

    mutex_lock(&hc->qh_reclaim_lock);
    spin_lock(&hc->lock);

    struct ehci_qh *prev = hc->async_dummy_qh;
    struct ehci_qh *curr;
    int found = 0;

    while (1) {
        uint32_t next_phy = prev->horiz_link & ~0x1F;
        if (next_phy == 0 || next_phy == EHCI_PTR_TERM) {
            break;
        }

        curr = (struct ehci_qh *)easy_phy2linear(next_phy);
        if (curr == qh) {
            prev->horiz_link = qh->horiz_link;
            clflush(prev);
            found = 1;
            break;
        }

        prev = curr;
        if (curr == hc->async_dummy_qh) {
            break;
        }
    }

    spin_unlock(&hc->lock);
    if (!found) {
        mutex_unlock(&hc->qh_reclaim_lock);
        return false;
    }

    uint32_t op_base = hc->cap_length;
    for (int ms = 0; ms < EHCI_START_TIMEOUT_MS; ms++) {
        uint32_t cmd = ehci_read32(hc, op_base + EHCI_USBCMD);
        uint32_t status = ehci_read32(hc, op_base + EHCI_USBSTS);
        if (status & EHCI_STS_HALTED) {
            ehci_free_qh_page(qh);
            mutex_unlock(&hc->qh_reclaim_lock);
            return true;
        }
        if (!(cmd & EHCI_CMD_ASE) && !(status & EHCI_STS_ASS)) {
            ehci_free_qh_page(qh);
            mutex_unlock(&hc->qh_reclaim_lock);
            return true;
        }
        if ((cmd & EHCI_CMD_ASE) && (status & EHCI_STS_ASS)) {
            /* Acknowledge stale IAA before ringing a new doorbell. */
            ehci_write32(hc, op_base + EHCI_USBSTS, EHCI_STS_IAA);
            ehci_write32(hc, op_base + EHCI_USBCMD, cmd | EHCI_CMD_IAAD);
            for (int wait = 0; wait < EHCI_START_TIMEOUT_MS; wait++) {
                uint32_t wait_status = ehci_read32(hc, op_base + EHCI_USBSTS);
                uint32_t wait_cmd = ehci_read32(hc, op_base + EHCI_USBCMD);
                if ((wait_status & EHCI_STS_IAA) &&
                    !(wait_cmd & EHCI_CMD_IAAD)) {
                    ehci_write32(hc, op_base + EHCI_USBSTS, EHCI_STS_IAA);
                    ehci_free_qh_page(qh);
                    mutex_unlock(&hc->qh_reclaim_lock);
                    return true;
                }
                mdelay(1);
            }
            break;
        }
        mdelay(1);
    }
    wb_printf("[ EHCI  ] Async Advance timeout; retaining unlinked QH\n");
    mutex_unlock(&hc->qh_reclaim_lock);
    return false;
}

void ehci_destroy_qh(struct ehci_controller *hc, struct ehci_qh *qh) {
    (void)ehci_destroy_qh_checked(hc, qh);
}

/* Caller holds hc->tt_lock and has waited for the failed qTD to retire. */
static int ehci_clear_tt_control_locked(struct ehci_controller *hc,
                                         struct ehci_device *parent,
                                         uint8_t port, uint8_t address,
                                         uint32_t error_token)
{
    uint8_t setup[8];
    uint8_t direction_in =
        (error_token & EHCI_QTD_PID_MASK) == EHCI_QTD_PID_IN;
    if (usb_hub_clear_tt_control_setup(setup, parent->hub_protocol, port,
                                       address, direction_in) != 0 ||
        ehci_submit_control_request_detail(hc, parent, setup,
                                            NULL, 0, 0, NULL) != 0) {
        ehci_mark_tt_faulted(parent);
        return -1;
    }
    return 0;
}

/* The root-port address-zero QH is high-speed. A child behind a HS Hub
 * needs its own TT route, and the address-zero request must finish before
 * this temporary QH can be unlinked and reclaimed. */
static int ehci_submit_address_zero(struct ehci_controller *hc,
                                     struct ehci_device *parent,
                                     uint8_t port, uint8_t speed,
                                     uint16_t max_packet,
                                     const uint8_t setup[8], void *data,
                                     int length, int direction,
                                     uint32_t *error_token)
{
    if (error_token) *error_token = 0;
    if (!hc || !setup) return -1;
    if (speed == EHCI_SPEED_HIGH) {
        if (parent && (parent->hc != hc || !parent->is_hub ||
                       parent->speed != EHCI_SPEED_HIGH || !port ||
                       port > parent->hub_ports))
            return -1;
        return ehci_submit_control_request_detail(hc, NULL, setup, data,
                                                   length, direction,
                                                   error_token);
    }
    if (!parent || parent->hc != hc || !parent->is_hub ||
        parent->speed != EHCI_SPEED_HIGH ||
        (parent->hub_protocol != 1 && parent->hub_protocol != 2) ||
        !parent->address || !port || port > parent->hub_ports)
        return -1;
    mutex_lock(&hc->tt_lock);
    if (ehci_tt_faulted(parent)) {
        mutex_unlock(&hc->tt_lock);
        return -1;
    }
    struct ehci_qh *qh = ehci_create_qh(hc, 0, 0, max_packet, speed,
                                        parent->address, port);
    if (!qh) {
        mutex_unlock(&hc->tt_lock);
        return -1;
    }
    struct ehci_device address_zero = {
        .hc = hc, .qh_control = qh,
        .qh_control_phy = (uint64_t)easy_linear2phy(qh),
    };
    uint32_t halted_token = 0;
    int result = ehci_submit_control_request_detail(
        hc, &address_zero, setup, data, length, direction,
        &halted_token);
    if (error_token) *error_token = halted_token;
    if (!ehci_destroy_qh_checked(hc, qh)) {
        if (error_token) *error_token = 0;
        ehci_mark_tt_faulted(parent);
        mutex_unlock(&hc->tt_lock);
        return -1;
    }
    if (halted_token & EHCI_QTD_HALTED) {
        (void)ehci_clear_tt_control_locked(hc, parent, port, 0,
                                            halted_token);
    }
    mutex_unlock(&hc->tt_lock);
    return result;
}

/* A child reaches address zero only after its parent Hub port was reset by
 * the same topology worker. Root ports are reset here. */
static int ehci_capacity_command_retry(struct ehci_device *dev, uint8_t *cdb,
                                        uint8_t cdb_length, uint8_t *data,
                                        uint8_t data_length)
{
    for (int attempt = 0; attempt < 5; attempt++) {
        memset(data, 0, data_length);
        int ret = ehci_submit_scsi_command(dev, cdb, cdb_length, data,
                                            data_length, 1, NULL);
        if (ret == 0) return 0;
        if (ret != USB_BOT_COMMAND_FAILED) return -1;
        uint8_t sense_cdb[6] = {0x03, 0, 0, 0, 18, 0};
        uint8_t sense[18] = {0};
        if (ehci_submit_scsi_command(dev, sense_cdb, sizeof(sense_cdb),
                                      sense, sizeof(sense), 1, NULL) != 0)
            return -1;
        wb_printf("[ EHCI  ] READ CAPACITY sense addr %d key=%#x asc=%#x ascq=%#x\n",
                  dev->address, sense[2] & 0x0f, sense[12], sense[13]);
        if (!usb_scsi_sense_retryable(sense) || attempt == 4)
            return -1;
        mdelay(100);
    }
    return -1;
}

static struct ehci_device *ehci_enumerate_device(struct ehci_controller *hc,
                                                 struct ehci_device *parent,
                                                 int port, uint8_t speed) {
    uint8_t setup[8];
    uint8_t buf[64];
    int ret;
    struct ehci_device *dev = NULL;
    uint16_t max_packet_size;
    uint8_t *conf_buf = NULL;
    uint16_t total_len;
    usb_bot_interface_t bot;
    usb_hub_interface_t hub_if;
    int hub_protocol = -1;
    const char *stage = "device descriptor header";
    uint8_t *failed = parent ? &parent->hub_failed_address[port - 1] :
                               &hc->root_failed_address[port];

    if (!parent) {
        // Root-port reset owns the address-zero handoff and address release.
        int port_result = ehci_port_reset(hc, port);
        if (port_result != 0) {
            if (port_result > 0)
                wb_printf("[ EHCI  ] port %d handed to companion\n", port);
            return NULL;
        }
        ehci_release_failed_address(hc, failed);
        ehci_release_retired_addresses(hc,
                                      hc->root_retired_addresses[port]);
    }

    // 2. 获取设备描述符前8字节（得到最大包长）
    setup[0] = 0x80;                     // 方向 IN
    setup[1] = USB_REQ_GET_DESCRIPTOR;
    setup[2] = 0;
    setup[3] = USB_DESC_DEVICE;
    setup[4] = 0;
    setup[5] = 0;
    setup[6] = 8;
    setup[7] = 0;

    memset(buf, 0, sizeof(buf));
    uint32_t error_token = 0;
    ret = ehci_submit_address_zero(hc, parent, port, speed,
                                   speed == EHCI_SPEED_HIGH ? 64 : 8,
                                   setup, buf, 8, 1, &error_token);
    uint8_t first_packet_size;
    if (ret != 8 || usb_device_ep0_packet_size(buf, 8,
                                               speed == EHCI_SPEED_HIGH,
                                               &first_packet_size) != 0) {
        wb_printf("[ EHCI  ] enumeration failed port %d at %s: ret=%d qTD token %#x\n",
                  port, stage, ret, error_token);
        return NULL;
    }
    max_packet_size = first_packet_size;

    // 3. 分配设备结构
    dev = kmalloc(sizeof(struct ehci_device));
    if (!dev) {
        wb_printf("[ EHCI  ] enumeration failed port %d: device allocation\n",
                  port);
        return NULL;
    }
    memset(dev, 0, sizeof(*dev));
    dev->hc = (void*)hc;
    mutex_init(&dev->bot_lock);
    dev->port = parent ? parent->port : port;
    dev->parent = parent;
    dev->parent_port = parent ? port : 0;
    dev->max_packet_size = max_packet_size;
    dev->speed = speed;
    uint8_t tt_address = parent && speed != EHCI_SPEED_HIGH ?
                         parent->address : 0;
    uint8_t tt_port = tt_address ? port : 0;

    // 4. 分配新地址
    dev->address = ehci_reserve_address(hc);
    if (!dev->address) {
        wb_printf("[ EHCI  ] no free address on root port %d\n", port);
        kfree(dev);
        return NULL;
    }
    if (parent)
        wb_printf("[ EHCI  ] assigning address %d below Hub %d port %d\n",
                  dev->address, parent->address, port);
    else
        wb_printf("[ EHCI  ] assigning address %d on root port %d\n",
                  dev->address, port);
    setup[0] = 0x00;                       // OUT
    setup[1] = USB_REQ_SET_ADDRESS;
    setup[2] = dev->address;
    setup[3] = 0;
    setup[4] = 0;
    setup[5] = 0;
    setup[6] = 0;
    setup[7] = 0;
    ret = ehci_submit_address_zero(hc, parent, port, speed,
                                   max_packet_size, setup, NULL, 0, 0,
                                   NULL);
    if (ret != 0) {
        wb_printf("[ EHCI  ] SET_ADDRESS %d failed on port %d: ret=%d\n",
                  dev->address, port, ret);
        ehci_note_failed_address(failed, dev->address);
        kfree(dev);
        return NULL;
    }
    mdelay(2);                              // 等待地址生效

    // 5. 为设备创建控制端点 QH（使用新地址，端点0，最大包长）
    dev->qh_control = ehci_create_qh(hc, dev->address, 0,
                                     max_packet_size, speed,
                                     tt_address, tt_port);
    if (!dev->qh_control) {
        wb_printf("[ EHCI  ] enumeration failed port %d addr %d: control QH allocation\n",
                  port, dev->address);
        ehci_note_failed_address(failed, dev->address);
        kfree(dev);
        return NULL;
    }
    dev->qh_control_phy = (uint64_t)easy_linear2phy(dev->qh_control);

    // 6. 获取完整设备描述符（18字节）
    setup[0] = 0x80;
    setup[1] = USB_REQ_GET_DESCRIPTOR;
    setup[2] = 0;
    setup[3] = USB_DESC_DEVICE;
    setup[4] = 0;
    setup[5] = 0;
    setup[6] = 18;
    setup[7] = 0;
    memset(buf, 0, sizeof(buf));
    stage = "device descriptor";
    ret = ehci_submit_control_request(hc, dev, setup, buf, 18, 1);
    if (ret != 18 || usb_device_descriptor_valid(buf, 18,
                                                max_packet_size) != 0) {
        goto err;
    }
    dev->vendor_id = (uint16_t)buf[8] | ((uint16_t)buf[9] << 8);
    dev->product_id = (uint16_t)buf[10] | ((uint16_t)buf[11] << 8);
    if (buf[4] == 9) {
        hub_protocol = usb_high_speed_hub_protocol(buf, 18);
        if (hub_protocol < 0) {
            stage = "high-speed Hub protocol";
            goto err;
        }
    }

    // 7. 获取配置描述符总长度
    setup[0] = 0x80;
    setup[1] = USB_REQ_GET_DESCRIPTOR;
    setup[2] = 0;
    setup[3] = USB_DESC_CONFIGURATION;
    setup[4] = 0;
    setup[5] = 0;
    setup[6] = 9;
    setup[7] = 0;
    memset(buf, 0, sizeof(buf));
    stage = "configuration header";
    ret = ehci_submit_control_request(hc, dev, setup, buf, 9, 1);
    if (ret != 9 || usb_config_total_length(buf, 9, &total_len) != 0) {
        goto err;
    }

    // 8. 读取完整配置描述符
    stage = "configuration buffer";
    conf_buf = kmalloc(total_len);
    if (!conf_buf) {
        ret = -1;
        goto err;
    }
    memset(conf_buf, 0, total_len);
    setup[6] = total_len & 0xFF;
    setup[7] = total_len >> 8;
    stage = "configuration descriptor";
    ret = ehci_submit_control_request(hc, dev, setup, conf_buf, total_len, 1);
    if (ret != total_len) {
        goto err;
    }

    // 9. 共用解析器检查完整边界，并只选择 alt 0 的目标接口。
    stage = hub_protocol > 0 ? "Hub interface" : "BOT interface";
    ret = hub_protocol > 0 ?
          usb_find_hub_interface(conf_buf, total_len, &hub_if) :
          usb_find_bot_interface(conf_buf, total_len, &bot);
    kfree(conf_buf);
    conf_buf = NULL;
    if (ret != 0 || (hub_protocol < 0 &&
        (bot.bulk_in_packet > 512 || bot.bulk_out_packet > 512)))
        goto err;

    if (hub_protocol > 0) {
        uint16_t period;
        uint8_t s_mask;
        stage = "Hub interrupt interval";
        if (ehci_interrupt_interval(hub_if.interval, &period, &s_mask) != 0) {
            ret = -1;
            goto err;
        }
        dev->is_hub = 1;
        dev->hub_scan_pending = true;
        dev->hub_protocol = hub_protocol;
        dev->hub_interrupt_in = hub_if.interrupt_in;
        dev->hub_interrupt_interval = hub_if.interval;
        dev->hub_interrupt_packet = hub_if.interrupt_packet;
    } else {
        dev->is_mass_storage = 1;
        dev->bulk_in_ep = bot.bulk_in;
        dev->bulk_out_ep = bot.bulk_out;
        dev->bulk_interface = bot.interface_number;
        dev->bulk_in_packet = bot.bulk_in_packet;
        dev->bulk_out_packet = bot.bulk_out_packet;
        dev->qh_bulk_in = ehci_create_qh(hc, dev->address,
                                         bot.bulk_in & 0x0f,
                                         bot.bulk_in_packet, speed,
                                         tt_address, tt_port);
        stage = "bulk IN QH";
        if (!dev->qh_bulk_in) {
            ret = -1;
            goto err;
        }
        dev->qh_bulk_in_phy = (uint64_t)easy_linear2phy(dev->qh_bulk_in);
        dev->qh_bulk_out = ehci_create_qh(hc, dev->address,
                                          bot.bulk_out & 0x0f,
                                          bot.bulk_out_packet, speed,
                                          tt_address, tt_port);
        stage = "bulk OUT QH";
        if (!dev->qh_bulk_out) {
            ret = -1;
            goto err;
        }
        dev->qh_bulk_out_phy = (uint64_t)easy_linear2phy(dev->qh_bulk_out);
    }

    // 10. 设置配置
    setup[0] = 0x00;
    setup[1] = USB_REQ_SET_CONFIGURATION;
    setup[2] = hub_protocol > 0 ? hub_if.configuration : bot.configuration;
    setup[3] = 0;
    setup[4] = 0;
    setup[5] = 0;
    setup[6] = 0;
    setup[7] = 0;
    stage = "SET_CONFIGURATION";
    ret = ehci_submit_control_request(hc, dev, setup, NULL, 0, 0);
    if (ret != 0) {
        goto err;
    }

    if (hub_protocol > 0) {
        uint8_t hub_data[7 + 2 * USB_HUB_BITMAP_BYTES] = {0};
        usb_hub_descriptor_t descriptor;
        uint16_t length = sizeof(hub_data);
        uint8_t hub_setup[8] = {
            0xa0, USB_HUB_REQ_GET_DESCRIPTOR, 0, USB_HUB_DESC_TYPE,
            0, 0, length & 0xff, length >> 8
        };
        stage = "Hub descriptor";
        ret = ehci_submit_control_request(hc, dev, hub_setup,
                                          hub_data, length, 1);
        if (ret < 0 || usb_parse_hub_descriptor(hub_data, ret,
                                                &descriptor) != 0 ||
            hub_if.interrupt_packet < (descriptor.ports + 1 + 7) / 8) {
            ret = -1;
            goto err;
        }
        dev->hub_ports = descriptor.ports;
        dev->hub_power_good_2ms = descriptor.power_good_2ms;
        return dev;
    }

    // 11. 读取容量。刚复位的设备可能先报告 UNIT ATTENTION。
    uint8_t cdb10[10] = {0x25};
    uint8_t capacity10[8];
    stage = "READ CAPACITY(10)";
    ret = ehci_capacity_command_retry(dev, cdb10, sizeof(cdb10),
                                      capacity10, sizeof(capacity10));
    if (ret != 0) goto err;
    if (capacity10[0] == 0xff && capacity10[1] == 0xff &&
        capacity10[2] == 0xff && capacity10[3] == 0xff) {
        uint8_t cdb16[16] = {0x9e, 0x10};
        uint8_t capacity16[32];
        cdb16[13] = sizeof(capacity16);
        stage = "READ CAPACITY(16)";
        ret = ehci_capacity_command_retry(dev, cdb16, sizeof(cdb16),
                                          capacity16, sizeof(capacity16));
        if (ret != 0) goto err;
        stage = "capacity validation";
        if (usb_scsi_capacity16(capacity16, &dev->block_count,
                                &dev->block_size) != 0 ||
            dev->block_count <= UINT32_MAX) {
            ret = -1;
            goto err;
        }
    } else {
        uint32_t blocks;
        stage = "capacity validation";
        if (usb_scsi_capacity10(capacity10, &blocks,
                                &dev->block_size) != 0) {
            ret = -1;
            goto err;
        }
        dev->block_count = blocks;
    }
    if (dev->block_size != 512 && dev->block_size != 4096) {
        stage = "unsupported logical block size";
        ret = -1;
        goto err;
    }
    dev->cache_policy = usb_scsi_probe_cache(ehci_cache_command, dev);
    return dev;

err:
    wb_printf("[ EHCI  ] enumeration failed port %d addr %d at %s: ret=%d\n",
              port, dev->address, stage, ret);
    // 清理已创建的 QH 和设备结构
    if (conf_buf)
        kfree(conf_buf);
    if (dev->qh_control) {
        ehci_destroy_qh(hc, dev->qh_control);
    }
    if (dev->qh_bulk_in) {
        ehci_destroy_qh(hc, dev->qh_bulk_in);
    }
    if (dev->qh_bulk_out) {
        ehci_destroy_qh(hc, dev->qh_bulk_out);
    }
    ehci_note_failed_address(failed, dev->address);
    kfree(dev);
    return NULL;
}

static int ehci_block_rw(struct block_device *dev, uint64_t lba,
                          uint32_t count, void *buffer, int write)
{
    if (!count) return 0;
    if (!buffer || lba >= dev->total_blocks ||
        count > dev->total_blocks - lba) return -1;
    struct ehci_device *edev = dev->private_data;
    if (!edev || !edev->block_size ||
        edev->block_size > EHCI_RW_CHUNK_BYTES)
        return -1;
    uint32_t max_blocks = EHCI_RW_CHUNK_BYTES / edev->block_size;
    uint32_t done = 0;
    while (done < count) {
        uint32_t chunk = count - done > max_blocks ?
                         max_blocks : count - done;
        if (ehci_submit_rw_request(edev, write, lba + done, chunk,
                                   (uint8_t *)buffer +
                                   (size_t)done * edev->block_size) != 0)
            return -1;
        done += chunk;
    }
    return 0;
}

static int ehci_block_read(struct block_device* dev,uint64_t lba,uint32_t count,void* buffer){
    return ehci_block_rw(dev, lba, count, buffer, 0);
}

static int ehci_block_write(struct block_device* dev,uint64_t lba,uint32_t count,const void* buffer){
    return ehci_block_rw(dev, lba, count, (void *)buffer, 1);
}

static int ehci_block_flush(struct block_device *disk)
{
    struct ehci_device *dev = disk->private_data;
    if (dev->cache_policy == USB_SCSI_CACHE_WRITE_THROUGH ||
        dev->cache_policy == USB_SCSI_CACHE_WCE_DISABLED) return 0;
    if (dev->cache_policy != USB_SCSI_CACHE_FLUSH10 &&
        dev->cache_policy != USB_SCSI_CACHE_FLUSH16) return -1;
    uint8_t cdb[16] = {0};
    uint8_t length = dev->cache_policy == USB_SCSI_CACHE_FLUSH16 ? 16 : 10;
    cdb[0] = length == 16 ? 0x91 : 0x35;
    return ehci_submit_scsi_command(dev, cdb, length,
                                    NULL, 0, 0, NULL) == 0 ? 0 : -1;
}

static int ehci_register_block_device(struct ehci_device *dev)
{
    block_device_t *bdev = kmalloc(sizeof(real_device_t));
    if (!bdev) return -1;
    memset(bdev, 0, sizeof(real_device_t));
    bdev->total_blocks = dev->block_count;
    bdev->block_size = dev->block_size;
    bdev->bus = BLOCK_BUS_USB;
    bdev->pci_address = ((uint32_t)dev->hc->bus << 16) |
                        ((uint32_t)dev->hc->dev << 11) |
                        ((uint32_t)dev->hc->func << 8);
    struct ehci_device *root = dev;
    while (root->parent) root = root->parent;
    bdev->controller_port = root->port + 1;
    bdev->vendor_id = dev->vendor_id;
    bdev->product_id = dev->product_id;
    bdev->usb_speed_kbps = dev->speed == EHCI_SPEED_HIGH ? 480000 :
                           dev->speed == EHCI_SPEED_FULL ? 12000 : 1500;
    bdev->private_data = dev;
    bdev->type = BLOCK_DISK;
    bdev->removable_usb = 1;

    bdev->read  = ehci_block_read;
    bdev->write = dev->cache_policy == USB_SCSI_CACHE_UNSAFE ?
                  NULL : ehci_block_write;
    bdev->flush = ehci_block_flush;
    wb_printf("[ EHCI  ] USB cache policy: %s\n",
              usb_scsi_cache_policy_name(dev->cache_policy));

    if (block_register(bdev,false)) {
        kfree(bdev);
        return -1;
    }
    dev->disk = bdev;
    return 0;
}

static void ehci_retire_device_addresses(struct ehci_device *dev)
{
    struct ehci_controller *hc = dev->hc;
    uint8_t *retired = dev->parent ?
        dev->parent->hub_retired_addresses[dev->parent_port - 1] :
        hc->root_retired_addresses[dev->port];
    retired[dev->address / 8] |= 1u << (dev->address % 8);
    /* A removed Hub takes its downstream port state with it. Its upstream
     * reset/disconnect is the next safe point for those addresses. */
    for (uint8_t port = 0; port < dev->hub_ports; port++) {
        uint8_t failed = dev->hub_failed_address[port];
        if (failed) retired[failed / 8] |= 1u << (failed % 8);
        for (int byte = 0; byte < 16; byte++)
            retired[byte] |= dev->hub_retired_addresses[port][byte];
    }
}

/* Single topology worker owns dev. A failed unpublish leaves dev attached so
 * the worker retries without reusing the address or endpoint QHs. */
static int ehci_detach_device_ex(struct ehci_device *dev, bool *dma_stopped)
{
    if (dma_stopped) *dma_stopped = false;
    if (!dev) return 0;
    struct ehci_controller *hc = dev->hc;
    for (uint8_t port = 0; port < dev->hub_ports; port++) {
        if (!dev->children[port]) continue;
        if (ehci_detach_device_ex(dev->children[port], NULL) != 0)
            return -1;
        dev->children[port] = NULL;
    }
    block_device_t *disk = dev->disk;
    if (disk && block_disk_quiesce(disk) != 0)
        return -1;
    ehci_cancel_address(hc, dev->address);
    if (dev->hub_status_qh &&
        ehci_periodic_qh_remove(hc, dev->hub_status_qh) != 0)
        return -1;
    dev->hub_status_qh = NULL;
    if (disk) {
        while (block_disk_finish_offline(disk) != 0)
            sys_yield();
        /* No admitted block callback can dereference the old USB object. */
        disk->private_data = NULL;
        if (block_disk_unpublish(disk) != 0)
            return -1;
        dev->disk = NULL;
    }
    bool stopped = true;
    if (dev->qh_control)
        stopped &= ehci_destroy_qh_checked(hc, dev->qh_control);
    if (dev->qh_bulk_in)
        stopped &= ehci_destroy_qh_checked(hc, dev->qh_bulk_in);
    if (dev->qh_bulk_out)
        stopped &= ehci_destroy_qh_checked(hc, dev->qh_bulk_out);
    if (dma_stopped) *dma_stopped = stopped;
    ehci_retire_device_addresses(dev);
    kfree(dev);
    return 0;
}

int ehci_detach_device(struct ehci_device *dev)
{
    return ehci_detach_device_ex(dev, NULL);
}

/* The topology worker owns the Hub and retains it if the HC cannot prove the
 * periodic QH is no longer reachable by DMA. */
static int ehci_start_hub_status(struct ehci_device *dev)
{
    int ret = ehci_periodic_qh_add(dev->hc, dev->address,
                                  dev->hub_interrupt_in & 0x0f,
                                  dev->hub_interrupt_packet,
                                  dev->hub_interrupt_interval,
                                  &dev->hub_status_qh);
    if (ret != 0)
        wb_printf("[ EHCI  ] Hub addr %d status endpoint unavailable\n",
                  dev->address);
    else
        wb_printf("[ EHCI  ] Hub addr %d protocol %d ports %d status endpoint ready\n",
                  dev->address, dev->hub_protocol, dev->hub_ports);
    return ret;
}

static int ehci_hub_feature(struct ehci_device *hub, uint8_t port,
                            uint8_t request, uint16_t feature)
{
    uint8_t setup[8] = {
        0x23, request, feature & 0xff, feature >> 8,
        port, 0, 0, 0
    };
    return ehci_submit_control_request(hub->hc, hub, setup, NULL, 0, 0);
}

static int ehci_hub_port_status(struct ehci_device *hub, uint8_t port,
                                uint16_t *status, uint16_t *change)
{
    uint8_t setup[8] = {0xa3, USB_HUB_REQ_GET_STATUS, 0, 0,
                        port, 0, 4, 0};
    uint8_t data[4] = {0};
    if (ehci_submit_control_request(hub->hc, hub, setup, data, 4, 1) != 4)
        return -1;
    *status = (uint16_t)data[0] | ((uint16_t)data[1] << 8);
    *change = (uint16_t)data[2] | ((uint16_t)data[3] << 8);
    return 0;
}

static int ehci_hub_local_status(struct ehci_device *hub,
                                 uint16_t *status, uint16_t *change)
{
    uint8_t setup[8] = {0xa0, USB_HUB_REQ_GET_STATUS, 0, 0,
                        0, 0, 4, 0};
    uint8_t data[4] = {0};
    if (ehci_submit_control_request(hub->hc, hub, setup, data, 4, 1) != 4)
        return -1;
    *status = (uint16_t)data[0] | ((uint16_t)data[1] << 8);
    *change = (uint16_t)data[2] | ((uint16_t)data[3] << 8);
    return 0;
}

static int ehci_hub_clear_local_change(struct ehci_device *hub,
                                       uint16_t feature)
{
    uint8_t setup[8] = {0x20, USB_HUB_REQ_CLEAR_FEATURE,
                        feature & 0xff, feature >> 8, 0, 0, 0, 0};
    return ehci_submit_control_request(hub->hc, hub, setup, NULL, 0, 0);
}

static int ehci_hub_status_once(struct ehci_device *hub, uint8_t *bitmap,
                                uint8_t length)
{
    if (!hub->hub_status_qh || !length ||
        length > hub->hub_interrupt_packet ||
        length > USB_HUB_BITMAP_BYTES)
        return -1;
    if (!hub->hub_status_qh->pending_qtd_phy) {
        int started = ehci_interrupt_in_start(hub->hub_status_qh, length,
                                               hub->hub_interrupt_toggle);
        if (started != 0) return started;
    }
    int received = ehci_interrupt_in_poll(hub->hub_status_qh, bitmap);
    if (received >= 0)
        hub->hub_interrupt_toggle ^= 1;
    return received;
}

static void ehci_attach_device(struct ehci_device *dev, unsigned depth,
                                bool runtime);

static int ehci_scan_hub(struct ehci_device *hub, unsigned depth,
                          bool runtime)
{
    if (depth >= 4) {
        wb_printf("[ EHCI  ] Hub depth limit at addr %d\n", hub->address);
        return 0;
    }
    if (!hub->hub_status_qh) return -1;
    for (uint8_t port = 1; port <= hub->hub_ports; port++) {
        if (ehci_hub_feature(hub, port, USB_HUB_REQ_SET_FEATURE,
                             USB_HUB_FEAT_PORT_POWER) != 0) {
            wb_printf("[ EHCI  ] Hub %d port %d power failed\n",
                      hub->address, port);
            return -1;
        }
    }
    mdelay((uint32_t)hub->hub_power_good_2ms * 2 + 20);

    for (uint8_t port = 1; port <= hub->hub_ports; port++) {
        uint16_t status, change;
        if (ehci_hub_port_status(hub, port, &status, &change) != 0)
            continue;
        if ((change & USB_HUB_PORT_CONNECTION) &&
            ehci_hub_feature(hub, port, USB_HUB_REQ_CLEAR_FEATURE,
                              USB_HUB_FEAT_C_CONNECTION) != 0)
            continue;
        if (!(status & USB_HUB_PORT_CONNECTION)) {
            ehci_release_failed_address(hub->hc,
                                         &hub->hub_failed_address[port - 1]);
            ehci_release_retired_addresses(hub->hc,
                                            hub->hub_retired_addresses[port - 1]);
            continue;
        }
        hub->hub_retry_after[port - 1] =
            hpet_time_ns() + 1000000000ULL;
        if (!(status & USB_HUB_PORT_POWER) ||
            (status & USB_HUB_PORT_OVER_CURRENT))
            continue;
        mdelay(100);
        if (ehci_hub_port_status(hub, port, &status, &change) != 0 ||
            !(status & USB_HUB_PORT_CONNECTION) ||
            !(status & USB_HUB_PORT_POWER) ||
            (status & USB_HUB_PORT_OVER_CURRENT) ||
            ehci_hub_feature(hub, port, USB_HUB_REQ_SET_FEATURE,
                              USB_HUB_FEAT_PORT_RESET) != 0)
            continue;

        bool ready = false;
        for (int attempt = 0; attempt < 30; attempt++) {
            mdelay(10);
            if (ehci_hub_port_status(hub, port, &status, &change) != 0)
                break;
            if ((change & USB_HUB_PORT_RESET) &&
                !(status & USB_HUB_PORT_RESET)) {
                ready = (status & (USB_HUB_PORT_CONNECTION |
                                   USB_HUB_PORT_ENABLE |
                                   USB_HUB_PORT_POWER)) ==
                        (USB_HUB_PORT_CONNECTION | USB_HUB_PORT_ENABLE |
                         USB_HUB_PORT_POWER) &&
                        !(status & USB_HUB_PORT_OVER_CURRENT);
                break;
            }
        }
        if (ehci_hub_feature(hub, port, USB_HUB_REQ_CLEAR_FEATURE,
                              USB_HUB_FEAT_C_RESET) != 0 || !ready)
            continue;
        ehci_release_failed_address(hub->hc,
                                     &hub->hub_failed_address[port - 1]);
        ehci_release_retired_addresses(hub->hc,
                                        hub->hub_retired_addresses[port - 1]);
        if (change & USB_HUB_PORT_CONNECTION)
            ehci_hub_feature(hub, port, USB_HUB_REQ_CLEAR_FEATURE,
                              USB_HUB_FEAT_C_CONNECTION);
        if (change & USB_HUB_PORT_ENABLE)
            ehci_hub_feature(hub, port, USB_HUB_REQ_CLEAR_FEATURE,
                              USB_HUB_FEAT_C_ENABLE);
        if (!(status & USB_HUB_PORT_HIGH_SPEED)) {
            wb_printf("[ EHCI  ] Hub %d port %d needs TT split; skipped\n",
                      hub->address, port);
            hub->hub_retry_after[port - 1] = 0;
            continue;
        }
        mdelay(10); /* TRSTRCY: reset recovery before address-zero traffic. */
        struct ehci_device *child = ehci_enumerate_device(
            hub->hc, hub, port, EHCI_SPEED_HIGH);
        if (!child) continue;
        hub->children[port - 1] = child;
        hub->hub_retry_after[port - 1] = 0;
        ehci_attach_device(child, depth + 1, runtime);
    }
    return 0;
}

static void ehci_attach_device(struct ehci_device *dev, unsigned depth,
                                bool runtime)
{
    if (dev->is_mass_storage) {
        if (ehci_register_block_device(dev) != 0)
            wb_printf("[ EHCI  ] failed to register USB disk\n");
        else if (runtime)
            mbr_scan(dev->disk, false);
    } else if (dev->is_hub) {
        if (ehci_start_hub_status(dev) == 0 &&
            ehci_scan_hub(dev, depth, runtime) == 0)
            dev->hub_scan_pending = false;
        if (dev->hub_scan_pending)
            dev->hub_scan_retry_after =
                hpet_time_ns() + 1000000000ULL;
    }
}

void ehci_initial_scan(void) {
    struct ehci_controller *hc;
    list_for_each_entry(hc, &ehci_controllers, ehci_controller_list) {
        /* step 1: initialize the default control qh for address 0 */
        // 分配一页物理内存用于存放默认控制 QH
        uint64_t page_phys;
        struct ehci_qh *qh = ehci_alloc_qh_page(&page_phys);
        if (!qh) {
            // 分配失败，跳过此控制器
            continue;
        }

        // 设置端点特性：设备地址 0，端点 0，高速，硬件管理 toggle，最大包长 64
        uint32_t max_packet = 64;
        qh->ep_char = EHCI_EPCHAR_EPS_HIGH | EHCI_EPCHAR_DTC | (4 << 28) | (max_packet << 16);
        qh->ep_cap = 1 << 30;

        qh->current_qtd = 0;
        qh->next_qtd = qh->alt_qtd = EHCI_PTR_TERM;
        
        // 水平链接：插入到异步列表 dummy QH 之后
        struct ehci_qh *dummy_qh = hc->async_dummy_qh;

        // 新 QH 指向 dummy 原本指向的下一个
        qh->horiz_link = dummy_qh->horiz_link;
        // dummy 指向新 QH
        dummy_qh->horiz_link = page_phys | EHCI_PTR_TYPE_QH;

        clflush_range(qh, 128);
        clflush(dummy_qh);

        // 保存到控制器结构
        hc->default_control_qh = qh;
        hc->default_control_qh_phy = page_phys;
        /* step 2: enumerate all devices on ports */
        uint32_t op_base = hc->cap_length;  // 操作寄存器偏移
        for (int port = 0; port < hc->port_num; port++) {
            uint32_t reg = op_base + EHCI_PORTSC + port * 4;
            uint32_t portsc = ehci_read32(hc, reg);
            if (portsc & EHCI_PORTSC_CCS) {
                __asm__ __volatile__("nop");
                // 枚举设备
                struct ehci_device *dev = ehci_enumerate_device(
                    hc, NULL, port, EHCI_SPEED_HIGH);
                if (dev) {
                    hc->ports[port] = dev;
                    ehci_attach_device(dev, 0, false);
                }
            }
            ehci_ack_port_change(hc, reg, portsc);
        }
    }
}

static void ehci_poll_root_ports(struct ehci_controller *hc, bool allow_attach)
{
    if (hc->failed) return;
    for (int port = 0; port < hc->port_num; port++) {
        uint32_t reg = hc->cap_length + EHCI_PORTSC + 4 * port;
        uint32_t status = ehci_read32(hc, reg);
        if (!(status & EHCI_PORTSC_CCS)) hc->root_parked[port] = 0;
        if (!(status & EHCI_PORTSC_CCS))
            ehci_release_failed_address(hc, &hc->root_failed_address[port]);
        struct ehci_device *old = hc->ports[port];
        if (old && ((status & EHCI_PORTSC_CSC) ||
                    !(status & EHCI_PORTSC_CCS) ||
                    (status & EHCI_PORTSC_OWNER) ||
                    !(status & EHCI_PORTSC_PE))) {
            if (ehci_detach_device(old) != 0)
                continue; /* Leave change pending for retry. */
            hc->ports[port] = NULL;
            hc->root_retry_after[port] =
                hpet_time_ns() + 1000000000ULL;
            wb_printf("[ EHCI  ] root port %d disconnected\n", port);
        }
        if (!(status & EHCI_PORTSC_CCS)) {
            ehci_release_retired_addresses(hc,
                                          hc->root_retired_addresses[port]);
            /* While OWNER is set, EHCI's CCS may be clear even though the
             * companion still owns a live device. Do not seize the port. */
        }
        if (status & EHCI_PORT_CHANGE_BITS)
            ehci_ack_port_change(hc, reg, status);
        status = ehci_read32(hc, reg);
        if (!allow_attach || hc->ports[port] || hc->root_parked[port] ||
            !(status & EHCI_PORTSC_CCS) ||
            (status & EHCI_PORTSC_OWNER))
            continue;
        uint64_t now = hpet_time_ns();
        if (now < hc->root_retry_after[port]) continue;
        mdelay(100); /* Debounce before address-zero traffic. */
        status = ehci_read32(hc, reg);
        if (!(status & EHCI_PORTSC_CCS) || (status & EHCI_PORTSC_OWNER))
            continue;
        struct ehci_device *dev = ehci_enumerate_device(
            hc, NULL, port, EHCI_SPEED_HIGH);
        if (!dev) {
            hc->root_retry_after[port] =
                hpet_time_ns() + 1000000000ULL;
            ehci_ack_port_change(hc, reg, status);
            continue;
        }
        hc->ports[port] = dev;
        ehci_attach_device(dev, 0, true);
        ehci_ack_port_change(hc, reg, status);
        wb_printf("[ EHCI  ] root port %d attached address %d\n",
                  port, dev->address);
    }
}

/* No split request may start while tt_faulted is set. Call only after every
 * child has passed its offline barrier, while holding the controller TT lock. */
static int ehci_reset_hub_tts_locked(struct ehci_device *hub)
{
    if (hub->speed != EHCI_SPEED_HIGH || !hub->is_hub ||
        !hub->hub_ports || hub->hub_ports > USB_HUB_MAX_PORTS ||
        (hub->hub_protocol != 1 && hub->hub_protocol != 2))
        return -1;
    uint8_t last_port = hub->hub_protocol == 2 ? hub->hub_ports : 1;
    for (uint8_t port = 1; port <= last_port; port++) {
        uint8_t setup[8];
        if (usb_hub_reset_tt_setup(setup, hub->hub_protocol, port) != 0 ||
            ehci_submit_control_request_detail(hub->hc, hub, setup,
                                                NULL, 0, 0, NULL) != 0)
            return -1;
    }
    return 0;
}

/* Keep the subtree offline until both local status and its detach barrier
 * are known good. The next scan rechecks every port after power returns. */
static bool ehci_poll_hub_local_status(struct ehci_device *hub, uint64_t now)
{
    uint16_t status = 0, change = 0;
    hub->hub_status_retry_after = now + 1000000000ULL;
    bool good = ehci_hub_local_status(hub, &status, &change) == 0 &&
                !((status | change) &
                  ~(USB_HUB_STATUS_LOCAL_POWER |
                    USB_HUB_STATUS_OVER_CURRENT));
    if (good && (change & USB_HUB_STATUS_LOCAL_POWER))
        good = ehci_hub_clear_local_change(
                   hub, USB_HUB_FEAT_C_HUB_LOCAL_POWER) == 0;
    if (good && (change & USB_HUB_STATUS_OVER_CURRENT))
        good = ehci_hub_clear_local_change(
                   hub, USB_HUB_FEAT_C_HUB_OVER_CURRENT) == 0;
    good = good && !(status & (USB_HUB_STATUS_LOCAL_POWER |
                              USB_HUB_STATUS_OVER_CURRENT));
    /* Consume the previous report before detaching. A concurrent new report
     * remains set for the next scan instead of being lost by a final clear. */
    bool uncertain = __atomic_exchange_n(&hub->hub_status_uncertain, false,
                                          __ATOMIC_ACQ_REL);
    if (!good || ehci_tt_faulted(hub)) uncertain = true;
    if (uncertain) {
        bool detached = true;
        for (uint8_t port = 0; port < hub->hub_ports; port++) {
            struct ehci_device *child = hub->children[port];
            if (!child) continue;
            if (ehci_detach_device(child) != 0) {
                detached = false;
                continue;
            }
            hub->children[port] = NULL;
        }
        if (!good || !detached) {
            ehci_mark_hub_uncertain(hub);
            return false;
        }
        if (ehci_tt_faulted(hub)) {
            mutex_lock(&hub->hc->tt_lock);
            int reset = ehci_reset_hub_tts_locked(hub);
            if (reset == 0)
                __atomic_store_n(&hub->tt_faulted, false,
                                  __ATOMIC_RELEASE);
            mutex_unlock(&hub->hc->tt_lock);
            if (reset != 0) {
                ehci_mark_hub_uncertain(hub);
                return false;
            }
        }
    }
    wb_printf("[ EHCI  ] Hub %d local status %#x change %#x\n",
              hub->address, status, change);
    return true;
}

/* A port may report a short disconnect just after reset (including the
 * Panther Point RMH erratum). Retry only if it comes back, and only once. */
static bool ehci_hub_reconnected_after_failure(struct ehci_device *hub,
                                                uint8_t port)
{
    uint16_t status, change;
    if (ehci_hub_port_status(hub, port, &status, &change) != 0 ||
        ((status & USB_HUB_PORT_CONNECTION) &&
         !(change & USB_HUB_PORT_CONNECTION)))
        return false;
    for (int attempt = 0; attempt < 50; attempt++) {
        if ((status & (USB_HUB_PORT_CONNECTION | USB_HUB_PORT_POWER)) ==
            (USB_HUB_PORT_CONNECTION | USB_HUB_PORT_POWER) &&
            !(status & USB_HUB_PORT_OVER_CURRENT)) {
            return !(change & USB_HUB_PORT_CONNECTION) ||
                   ehci_hub_feature(hub, port, USB_HUB_REQ_CLEAR_FEATURE,
                                      USB_HUB_FEAT_C_CONNECTION) == 0;
        }
        mdelay(10);
        if (ehci_hub_port_status(hub, port, &status, &change) != 0)
            return false;
    }
    return false;
}

static void ehci_poll_hub(struct ehci_device *hub, unsigned depth,
                          bool allow_attach)
{
    if (depth >= 4 || hub->hc->failed)
        return;
    if (hub->hub_scan_pending && allow_attach) {
        uint64_t now = hpet_time_ns();
        if (now < hub->hub_scan_retry_after) return;
        hub->hub_scan_retry_after = now + 1000000000ULL;
        if (!hub->hub_status_qh && ehci_start_hub_status(hub) != 0)
            return;
        if (ehci_scan_hub(hub, depth, true) != 0) return;
        hub->hub_scan_pending = false;
    }
    if (!hub->hub_status_qh) return;
    uint64_t now = hpet_time_ns();
    if (ehci_hub_uncertain(hub) && now < hub->hub_status_retry_after)
        return;
    bool fallback_due = hub->hub_status_polling &&
                        now >= hub->hub_status_poll_after;
    bool was_polling = hub->hub_status_polling;
    uint8_t bitmap[USB_HUB_BITMAP_BYTES] = {0};
    uint8_t length = (hub->hub_ports + 1 + 7) / 8;
    /* A manual scan needs the current port state, regardless of whether the
     * Hub interrupt IN request is still pending or has just completed. */
    int changed = (allow_attach || ehci_hub_uncertain(hub) ||
                   (was_polling && !fallback_due)) ? -2 :
                  ehci_hub_status_once(hub, bitmap, length);
    if (changed == -3 && !was_polling)
        return;
    if (changed < 0 && changed != -2 && changed != -3) {
        hub->hub_status_polling = true;
        fallback_due = true;
        if (!was_polling)
            wb_printf("[ EHCI  ] Hub %d status interrupt failed; polling ports\n",
                      hub->address);
    } else if (changed > 0) {
        hub->hub_status_polling = false;
        if (was_polling)
            wb_printf("[ EHCI  ] Hub %d status interrupt restored\n",
                      hub->address);
    }
    if (fallback_due)
        hub->hub_status_poll_after = now + 1000000000ULL;

    bool force_scan = allow_attach || fallback_due ||
                      (was_polling && changed > 0);
    if (ehci_hub_uncertain(hub) ||
        force_scan || (changed > 0 && (bitmap[0] & 1u))) {
        if (!ehci_poll_hub_local_status(hub, now)) return;
        force_scan = true;
    }

    for (uint8_t port = 1; port <= hub->hub_ports; port++) {
        uint8_t index = port - 1;
        bool event = force_scan ||
                     (changed > 0 &&
                      (bitmap[port / 8] & (1u << (port % 8))));
        if (event) hub->hub_retry_after[index] = now + 1000000000ULL;
        if (!event && (!hub->hub_retry_after[index] ||
                       now < hub->hub_retry_after[index]))
            continue;

        uint16_t status, change;
        if (ehci_hub_port_status(hub, port, &status, &change) != 0) {
            hub->hub_retry_after[index] = now + 1000000000ULL;
            struct ehci_device *old = hub->children[index];
            if (old && ehci_detach_device(old) == 0)
                hub->children[index] = NULL;
            continue;
        }
        struct ehci_device *old = hub->children[index];
        if (old && ((change & USB_HUB_PORT_CONNECTION) ||
                    !(status & USB_HUB_PORT_CONNECTION) ||
                    !(status & USB_HUB_PORT_ENABLE) ||
                    !(status & USB_HUB_PORT_POWER) ||
                    (status & USB_HUB_PORT_OVER_CURRENT))) {
            if (ehci_detach_device(old) != 0)
                continue; /* Keep C_CONNECTION until the subtree retires. */
            hub->children[index] = NULL;
            wb_printf("[ EHCI  ] Hub %d port %d disconnected\n",
                      hub->address, port);
        }
        if ((change & USB_HUB_PORT_CONNECTION) &&
            ehci_hub_feature(hub, port, USB_HUB_REQ_CLEAR_FEATURE,
                              USB_HUB_FEAT_C_CONNECTION) != 0)
            continue;
        if ((change & USB_HUB_PORT_ENABLE) &&
            ehci_hub_feature(hub, port, USB_HUB_REQ_CLEAR_FEATURE,
                              USB_HUB_FEAT_C_ENABLE) != 0)
            continue;
        if ((change & USB_HUB_PORT_RESET) &&
            ehci_hub_feature(hub, port, USB_HUB_REQ_CLEAR_FEATURE,
                              USB_HUB_FEAT_C_RESET) != 0)
            continue;
        if ((change & USB_HUB_PORT_OVER_CURRENT) &&
            ehci_hub_feature(hub, port, USB_HUB_REQ_CLEAR_FEATURE,
                              USB_HUB_FEAT_C_OVER_CURRENT) != 0)
            continue;
        if (!(status & USB_HUB_PORT_CONNECTION)) {
            hub->hub_parked[index] = 0;
            ehci_release_failed_address(hub->hc,
                                         &hub->hub_failed_address[index]);
            ehci_release_retired_addresses(hub->hc,
                                            hub->hub_retired_addresses[index]);
            hub->hub_retry_after[index] = 0;
            continue;
        }
        if (!(status & USB_HUB_PORT_POWER) ||
            (status & USB_HUB_PORT_OVER_CURRENT)) {
            hub->hub_retry_after[index] = now + 1000000000ULL;
            continue;
        }
        if (hub->hub_parked[index]) {
            hub->hub_retry_after[index] = now + 1000000000ULL;
            continue;
        }
        if (hub->children[index]) {
            hub->hub_retry_after[index] = 0;
            continue;
        }
        if (!allow_attach) {
            hub->hub_retry_after[index] = 0;
            continue;
        }
        unsigned reconnect_retry = 0;
retry_hub_port:
        hub->hub_retry_after[index] = now + 1000000000ULL;
        mdelay(100);
        if (ehci_hub_port_status(hub, port, &status, &change) != 0 ||
            !(status & USB_HUB_PORT_CONNECTION) ||
            !(status & USB_HUB_PORT_POWER) ||
            (status & USB_HUB_PORT_OVER_CURRENT) ||
            ehci_hub_feature(hub, port, USB_HUB_REQ_SET_FEATURE,
                              USB_HUB_FEAT_PORT_RESET) != 0)
            continue;
        bool ready = false;
        for (int attempt = 0; attempt < 30; attempt++) {
            mdelay(10);
            if (ehci_hub_port_status(hub, port, &status, &change) != 0)
                break;
            if ((change & USB_HUB_PORT_RESET) &&
                !(status & USB_HUB_PORT_RESET)) {
                ready = (status & (USB_HUB_PORT_CONNECTION |
                                   USB_HUB_PORT_ENABLE |
                                   USB_HUB_PORT_POWER)) ==
                        (USB_HUB_PORT_CONNECTION | USB_HUB_PORT_ENABLE |
                         USB_HUB_PORT_POWER) &&
                        !(status & USB_HUB_PORT_OVER_CURRENT);
                break;
            }
        }
        if ((change & USB_HUB_PORT_RESET) &&
            ehci_hub_feature(hub, port, USB_HUB_REQ_CLEAR_FEATURE,
                              USB_HUB_FEAT_C_RESET) != 0)
            ready = false;
        if ((change & USB_HUB_PORT_ENABLE) &&
            ehci_hub_feature(hub, port, USB_HUB_REQ_CLEAR_FEATURE,
                              USB_HUB_FEAT_C_ENABLE) != 0)
            ready = false;
        if (!ready) continue;
        ehci_release_failed_address(hub->hc,
                                     &hub->hub_failed_address[index]);
        ehci_release_retired_addresses(hub->hc,
                                        hub->hub_retired_addresses[index]);
        if (!(status & USB_HUB_PORT_HIGH_SPEED)) {
            wb_printf("[ EHCI  ] Hub %d port %d needs TT split; skipped\n",
                      hub->address, port);
            hub->hub_retry_after[index] = 0;
            continue;
        }

        mdelay(10); /* TRSTRCY: reset recovery before address-zero traffic. */
        struct ehci_device *child = ehci_enumerate_device(
            hub->hc, hub, port, EHCI_SPEED_HIGH);
        if (!child) {
            if (!reconnect_retry &&
                ehci_hub_reconnected_after_failure(hub, port)) {
                reconnect_retry = 1;
                wb_printf("[ EHCI  ] Hub %d port %d reconnected; retrying reset once\n",
                          hub->address, port);
                goto retry_hub_port;
            }
            continue;
        }
        hub->children[index] = child;
        hub->hub_retry_after[index] = 0;
        ehci_attach_device(child, depth + 1, true);
        wb_printf("[ EHCI  ] Hub %d port %d attached address %d\n",
                  hub->address, port, child->address);
    }

    for (uint8_t port = 0; port < hub->hub_ports; port++) {
        struct ehci_device *child = hub->children[port];
        if (child && child->is_hub)
            ehci_poll_hub(child, depth + 1, allow_attach);
    }
}

static void ehci_quiesce_tree(struct ehci_device *dev)
{
    if (!dev) return;
    for (uint8_t port = 0; port < dev->hub_ports; port++)
        ehci_quiesce_tree(dev->children[port]);
    if (dev->disk) block_disk_quiesce(dev->disk);
}

/* A failed HC may still fetch async and periodic pages. Keep QHs and devices
 * until HCHalted and the worker's request retirement are both confirmed. */
static bool ehci_retire_failed_controller(struct ehci_controller *hc)
{
    spin_lock(&hc->lock);
    bool failed = hc->failed;
    bool safe = failed && !hc->active_req && !hc->retiring_req &&
                list_empty(&hc->req_queue) &&
                (ehci_read32(hc, hc->cap_length + EHCI_USBSTS) &
                 EHCI_STS_HALTED);
    spin_unlock(&hc->lock);
    if (!failed) return false;

    for (int port = 0; port < hc->port_num; port++)
        ehci_quiesce_tree(hc->ports[port]);
    if (!safe) return true;

    for (int port = 0; port < hc->port_num; port++) {
        struct ehci_device *dev = hc->ports[port];
        if (!dev) continue;
        if (ehci_detach_device(dev) != 0) continue;
        hc->ports[port] = NULL;
        wb_printf("[ EHCI  ] failed controller root port %d offline\n", port);
    }
    return true;
}

/* The topology worker owns device links and the port park state. */
static enum usb_unplug_result ehci_unplug_device(
    struct ehci_device **link, uint8_t *parked, uint64_t disk_id)
{
    struct ehci_device *dev = *link;
    if (!dev) return USB_UNPLUG_NOT_FOUND;
    if (dev->disk && dev->disk->id == disk_id) {
        block_device_t *disk = dev->disk;
        struct ehci_controller *hc = dev->hc;
        if (hc->failed) return USB_UNPLUG_FAILED;
        block_get(disk);
        if (block_disk_prepare_unplug(disk) != 0) {
            block_put(disk);
            return USB_UNPLUG_BUSY;
        }
        if (block_disk_flush_quiesced(disk) != 0) {
            if (!hc->failed)
                (void)block_disk_cancel_unplug(disk);
            block_put(disk);
            return USB_UNPLUG_FAILED;
        }
        *parked = 1;
        bool dma_stopped = false;
        int detached = ehci_detach_device_ex(dev, &dma_stopped);
        if (detached == 0) *link = NULL;
        enum usb_unplug_result result = detached == 0 &&
            (dma_stopped ||
             (ehci_read32(hc, hc->cap_length + EHCI_USBSTS) &
              EHCI_STS_HALTED)) &&
            (!hc->failed ||
             (ehci_read32(hc, hc->cap_length + EHCI_USBSTS) &
              EHCI_STS_HALTED)) ?
            USB_UNPLUG_SAFE : USB_UNPLUG_FAILED;
        block_put(disk);
        return result;
    }
    for (uint8_t port = 0; port < dev->hub_ports; port++) {
        enum usb_unplug_result result = ehci_unplug_device(
            &dev->children[port], &dev->hub_parked[port], disk_id);
        if (result != USB_UNPLUG_NOT_FOUND) return result;
    }
    return USB_UNPLUG_NOT_FOUND;
}

static enum usb_unplug_result ehci_manual_unplug(uint64_t disk_id)
{
    struct ehci_controller *hc;
    list_for_each_entry(hc, &ehci_controllers, ehci_controller_list)
        for (int port = 0; port < hc->port_num; port++) {
            enum usb_unplug_result result = ehci_unplug_device(
                &hc->ports[port], &hc->root_parked[port], disk_id);
            if (result != USB_UNPLUG_NOT_FOUND) return result;
        }
    return USB_UNPLUG_NOT_FOUND;
}

void ehci_topology_thread(void)
{
    uint64_t scanned = 0;
    uint64_t unplug_seen = 0;
    while (1) {
        uint64_t unplug = usb_unplug_generation();
        if (unplug != unplug_seen) {
            enum usb_unplug_result result =
                ehci_manual_unplug(usb_unplug_disk_id());
            usb_unplug_finished(USB_SCAN_EHCI, unplug, result);
            unplug_seen = unplug;
        }
        uint64_t requested = usb_scan_generation(USB_SCAN_EHCI);
        bool allow_attach = requested != scanned;
        struct ehci_controller *hc;
        list_for_each_entry(hc, &ehci_controllers, ehci_controller_list) {
            if (ehci_retire_failed_controller(hc)) continue;
            ehci_poll_root_ports(hc, allow_attach);
            for (int port = 0; port < hc->port_num; port++) {
                struct ehci_device *dev = hc->ports[port];
                if (dev && dev->is_hub)
                    ehci_poll_hub(dev, 0, allow_attach);
            }
        }
        if (allow_attach) {
            scanned = requested;
            usb_scan_finished(USB_SCAN_EHCI, scanned);
        }
        (void)sys_sleep_ms(allow_attach ? 10 : 250);
    }
}

static int ehci_submit_control_request_detail(struct ehci_controller *hc,
                                                struct ehci_device *dev,
                                                const uint8_t *setup,
                                                void *data, int len, int dir,
                                                uint32_t *error_token) {
    if (error_token) *error_token = 0;
    ehci_request_t *req = ehci_alloc_request();
    if (!req) return -1;

    memset(req, 0, sizeof(ehci_request_t));
    req->type = EHCI_REQ_CONTROL;
    req->hc = hc;
    req->dev = dev;
    memcpy(req->control.setup, setup, 8);
    req->control.data = data;
    req->control.data_len = len;
    req->control.dir = dir;
    req->finished = 0;

    // 确定使用的 QH
    if (dev == NULL) {
        // 地址 0 阶段，使用控制器的默认控制 QH
        req->qh = hc->default_control_qh;
    } else {
        // 使用设备的控制端点 QH
        req->qh = dev->qh_control;
    }
    if (!req->qh) {
        ehci_free_request(req);
        return -1;
    }

    init_wait_queue(&req->wq);

    if (ehci_enqueue_request(hc, req) != 0) {
        ehci_free_request(req);
        return -1;
    }

    sleep_on_locked(&req->wq);

    /* Control callers receive the actual data length, or a negative error. */
    int status = req->status < 0 ? req->status :
                 (int)req->control.actual_length;
    if (error_token) *error_token = req->error_token;
    ehci_free_request(req);
    return status;
}

static bool ehci_tt_device_valid(const struct ehci_device *dev)
{
    const struct ehci_device *parent = dev->parent;
    return dev->hc && dev->address && parent &&
           parent->hc == dev->hc && parent->is_hub &&
           parent->speed == EHCI_SPEED_HIGH &&
           (parent->hub_protocol == 1 || parent->hub_protocol == 2) &&
           parent->address && !ehci_tt_faulted(parent) &&
           dev->parent_port &&
           dev->parent_port <= parent->hub_ports;
}

static int ehci_submit_control_request(struct ehci_controller *hc,
                                        struct ehci_device *dev,
                                        const uint8_t *setup, void *data,
                                        int len, int dir)
{
    if (!dev || dev->speed == EHCI_SPEED_HIGH)
        return ehci_submit_control_request_detail(hc, dev, setup, data,
                                                   len, dir, NULL);
    if (dev->hc != hc || !ehci_tt_device_valid(dev))
        return -1;

    struct ehci_device *parent = dev->parent;
    /* The address-zero path uses this lock too. No other child split request
     * may run between a halted qTD and clearing its TT buffer. */
    mutex_lock(&hc->tt_lock);
    if (ehci_tt_faulted(parent)) {
        mutex_unlock(&hc->tt_lock);
        return -1;
    }
    uint32_t error_token = 0;
    int result = ehci_submit_control_request_detail(hc, dev, setup, data,
                                                     len, dir, &error_token);
    if (error_token & EHCI_QTD_HALTED) {
        if (ehci_clear_tt_control_locked(hc, parent, dev->parent_port,
                                          dev->address, error_token) != 0)
            result = -1;
    }
    mutex_unlock(&hc->tt_lock);
    return result;
}

static int ehci_bot_control(void *context, const uint8_t setup[8])
{
    struct ehci_device *dev = context;
    if (dev->speed == EHCI_SPEED_HIGH)
        return ehci_submit_control_request_detail(dev->hc, dev, setup,
                                                   NULL, 0, 0, NULL);
    /* BOT callers hold tt_lock through recovery; do not take it again. */
    uint32_t error_token = 0;
    int result = ehci_submit_control_request_detail(dev->hc, dev, setup,
                                                     NULL, 0, 0,
                                                     &error_token);
    if ((error_token & EHCI_QTD_HALTED) &&
        ehci_clear_tt_control_locked(dev->hc, dev->parent,
                                      dev->parent_port, dev->address,
                                      error_token) != 0)
        return -1;
    return result;
}

/* dev->bot_lock precedes hc->tt_lock. The latter remains held until BOT
 * recovery has finished, so no other split request can reuse the TT. */
static int ehci_bot_enter(struct ehci_device *dev)
{
    mutex_lock(&dev->bot_lock);
    if (dev->bot_reset_required ||
        (dev->speed != EHCI_SPEED_HIGH && !ehci_tt_device_valid(dev))) {
        mutex_unlock(&dev->bot_lock);
        return -1;
    }
    if (dev->speed != EHCI_SPEED_HIGH)
        mutex_lock(&dev->hc->tt_lock);
    if (dev->speed != EHCI_SPEED_HIGH &&
        ehci_tt_faulted(dev->parent)) {
        mutex_unlock(&dev->hc->tt_lock);
        mutex_unlock(&dev->bot_lock);
        return -1;
    }
    return 0;
}

static void ehci_bot_leave(struct ehci_device *dev)
{
    if (dev->speed != EHCI_SPEED_HIGH)
        mutex_unlock(&dev->hc->tt_lock);
    mutex_unlock(&dev->bot_lock);
}

/* The worker has retired the failed bulk TD before waking the caller. */
static int ehci_clear_tt_bulk_locked(struct ehci_device *dev,
                                      const ehci_request_t *req)
{
    uint8_t endpoint = req->bulk.phase == 0 ? dev->bulk_out_ep :
                       req->bulk.phase == 1 ?
                       (req->bulk.write ? dev->bulk_out_ep :
                                          dev->bulk_in_ep) :
                       dev->bulk_in_ep;
    uint8_t setup[8];
    if (req->bulk.phase > 2 ||
        usb_hub_clear_tt_bulk_setup(setup, dev->parent->hub_protocol,
                                     dev->parent_port, dev->address,
                                     endpoint) != 0 ||
        ehci_submit_control_request_detail(dev->hc, dev->parent,
                                            setup, NULL, 0, 0, NULL) != 0) {
        ehci_mark_tt_faulted(dev->parent);
        return -1;
    }
    return 0;
}

static int ehci_bot_complete(struct ehci_device *dev, ehci_request_t *req,
                             usb_bot_control_fn control, void *context);

static int ehci_bot_stall_can_read_csw(const ehci_request_t *req)
{
    const uint32_t other_errors = EHCI_QTD_DATABUFFERERR | EHCI_QTD_BABBLE |
                                  EHCI_QTD_XACTERR | EHCI_QTD_MISSEDMICRO |
                                  EHCI_QTD_SPLITXSTATE;
    return (req->type == EHCI_REQ_BULK ||
            req->type == EHCI_REQ_BULK_CSW) &&
           (req->bulk.phase == 1 || req->bulk.phase == 2) &&
           (req->bulk.phase != 1 || req->bulk.data_accounted) &&
           req->status < 0 && (req->error_token & EHCI_QTD_HALTED) &&
           !(req->error_token & other_errors);
}

enum { EHCI_BOT_RETRY_UNAVAILABLE = -3 };

/* The stalled data/CSW qTD has passed the worker's ASE/ASS retire barrier.
 * A data STALL may be followed by a CSW STALL; bound the CSW reads to two. */
static int ehci_retry_csw_locked(struct ehci_device *dev,
                                  const ehci_request_t *original)
{
    uint8_t endpoint = original->bulk.phase == 1 &&
                       original->bulk.write ? dev->bulk_out_ep :
                                              dev->bulk_in_ep;
    int attempts = original->bulk.phase == 1 ? 2 : 1;
    for (int attempt = 0; attempt < attempts; attempt++) {
        uint8_t clear[8] = {0x02, 0x01, 0, 0, endpoint, 0, 0, 0};
        if (ehci_bot_control(dev, clear) != 0)
            return EHCI_BOT_RETRY_UNAVAILABLE;
        if (endpoint & 0x80)
            dev->bulk_in_toggle = 0;
        else
            dev->bulk_out_toggle = 0;

        ehci_request_t *retry = ehci_alloc_request();
        if (!retry) return EHCI_BOT_RETRY_UNAVAILABLE;
        memset(retry, 0, sizeof(*retry));
        retry->type = EHCI_REQ_BULK_CSW;
        retry->dev = dev;
        retry->bulk.phase = 2;
        retry->bulk.write = original->bulk.write;
        retry->bulk.data_accounted = original->bulk.data_accounted;
        retry->bulk.data_expected_bytes = original->bulk.data_expected_bytes;
        retry->bulk.data_actual_bytes = original->bulk.data_actual_bytes;
        memcpy(retry->bulk.cbw, original->bulk.cbw, USB_BOT_CBW_LENGTH);
        init_wait_queue(&retry->wq);
        if (ehci_enqueue_request(dev->hc, retry) != 0) {
            ehci_free_request(retry);
            return EHCI_BOT_RETRY_UNAVAILABLE;
        }
        sleep_on_locked(&retry->wq);
        if (dev->speed != EHCI_SPEED_HIGH &&
            (retry->error_token & EHCI_QTD_HALTED) &&
            ehci_clear_tt_bulk_locked(dev, retry) != 0) {
            dev->bot_reset_required = 1;
            ehci_free_request(retry);
            return EHCI_BOT_RETRY_UNAVAILABLE;
        }
        if (attempt + 1 < attempts &&
            ehci_bot_stall_can_read_csw(retry)) {
            ehci_free_request(retry);
            endpoint = dev->bulk_in_ep;
            continue;
        }
        int result = ehci_bot_complete(dev, retry, ehci_bot_control, dev);
        ehci_free_request(retry);
        return result;
    }
    return EHCI_BOT_RETRY_UNAVAILABLE;
}

static int ehci_bot_finish_locked(struct ehci_device *dev,
                                   ehci_request_t *req)
{
    if (dev->speed != EHCI_SPEED_HIGH &&
        (req->error_token & EHCI_QTD_HALTED) &&
        ehci_clear_tt_bulk_locked(dev, req) != 0) {
        dev->bot_reset_required = 1;
        return USB_BOT_TRANSPORT_FAILED;
    }
    if (ehci_bot_stall_can_read_csw(req)) {
        int result = ehci_retry_csw_locked(dev, req);
        if (result != EHCI_BOT_RETRY_UNAVAILABLE)
            return result;
        if (dev->bot_reset_required) return USB_BOT_TRANSPORT_FAILED;
    }
    return ehci_bot_complete(dev, req, ehci_bot_control, dev);
}

/* Caller holds dev->bot_lock until recovery and request cleanup finish. */
static int ehci_bot_complete(struct ehci_device *dev, ehci_request_t *req,
                             usb_bot_control_fn control, void *context)
{
    int transport_status = req->status;
    int result = transport_status;
    if (result == 0)
        result = usb_bot_check_csw(req->bulk.cbw, req->bulk.csw,
                                   req->bulk.csw_actual_length);
    if (transport_status == 0 && result != USB_BOT_RESET_REQUIRED) {
        uint32_t residue = (uint32_t)req->bulk.csw[8] |
                           ((uint32_t)req->bulk.csw[9] << 8) |
                           ((uint32_t)req->bulk.csw[10] << 16) |
                           ((uint32_t)req->bulk.csw[11] << 24);
        if (!req->bulk.data_accounted ||
            req->bulk.data_expected_bytes < residue ||
            req->bulk.data_expected_bytes - residue >
                req->bulk.data_actual_bytes)
            result = USB_BOT_RESET_REQUIRED;
    }
    if (result != 0)
        wb_printf("[ EHCI  ] BOT addr %d opcode=%#x transport=%d csw_len=%d csw_status=%d result=%d\n",
                  dev->address, req->bulk.cbw[15], transport_status,
                  req->bulk.csw_actual_length, req->bulk.csw[12], result);
    if (transport_status != 0 || result == USB_BOT_RESET_REQUIRED) {
        if (usb_bot_reset_recovery(dev->bulk_interface, dev->bulk_in_ep,
                                   dev->bulk_out_ep, control,
                                   context) != 0)
            dev->bot_reset_required = 1;
        else
            dev->bulk_in_toggle = dev->bulk_out_toggle = 0;
    }
    return transport_status != 0 ? USB_BOT_TRANSPORT_FAILED : result;
}

static int ehci_submit_scsi_command(struct ehci_device *dev, uint8_t *cdb, int cdb_len,void *data, int data_len, int dir,ehci_request_t **tmp) {
    if (!cdb || cdb_len < 1 || cdb_len > 16 || data_len < 0 ||
        (data_len && !data)) return USB_BOT_TRANSPORT_FAILED;
    if (ehci_bot_enter(dev) != 0)
        return USB_BOT_TRANSPORT_FAILED;
    struct ehci_controller *hc = dev->hc;
    ehci_request_t *req = ehci_alloc_request();
    if (!req) {
        ehci_bot_leave(dev);
        return USB_BOT_TRANSPORT_FAILED;
    }

    memset(req, 0, sizeof(ehci_request_t));
    req->type = EHCI_REQ_BULK;
    req->dev = dev;
    req->bulk.write = (dir == 0);          // dir: 0=OUT (主机到设备), 1=IN (设备到主机)
    req->bulk.buffer = data;
    req->bulk.count = 0;                    // 不使用块读写，置0
    req->bulk.data_len = (uint32_t)data_len;
    req->bulk.cr3 = get_current()->cr3;     // 当前进程页表，用于地址转换
    req->finished = 0;
    init_wait_queue(&req->wq);

    // 构造 CBW (31 字节)
    uint32_t tag = atomic_inc_return(&hc->next_tag);
    usb_bot_make_cbw(req->bulk.cbw, tag, data_len, 0, dir, cdb, cdb_len);

    // CSW 清零
    memset(req->bulk.csw, 0, 13);

    // 将请求加入控制器队列
    if (ehci_enqueue_request(hc, req) != 0) {
        ehci_free_request(req);
        ehci_bot_leave(dev);
        return USB_BOT_TRANSPORT_FAILED;
    }

    sleep_on_locked(&req->wq);   // 等待完成

    int status = ehci_bot_finish_locked(dev, req);
    if (tmp)
        *tmp = req;               // 返回请求指针，由调用者负责释放
    else
        ehci_free_request(req);
    ehci_bot_leave(dev);
    return status;
}

static int ehci_submit_rw_request(struct ehci_device *dev, int write, uint64_t lba, uint32_t count, void *buffer) {
    if (count == 0) return 0;
    if (!buffer || !dev->block_size ||
        count > EHCI_RW_CHUNK_BYTES / dev->block_size ||
        lba >= dev->block_count ||
        count > dev->block_count - lba) return -1;
    if (ehci_bot_enter(dev) != 0)
        return -1;
    struct ehci_controller *hc = dev->hc;
    ehci_request_t *req = ehci_alloc_request();
    if (!req) {
        ehci_bot_leave(dev);
        return -1;
    }

    memset(req, 0, sizeof(ehci_request_t));
    req->type = EHCI_REQ_BULK;
    req->dev = dev;
    req->bulk.write = write;
    req->bulk.lba = lba;
    req->bulk.count = count;
    req->bulk.buffer = buffer;
    req->bulk.cr3 = get_current()->cr3;
    req->bulk.data_len = 0;
    req->finished = 0;
    init_wait_queue(&req->wq);

    uint8_t cdb[16], cdb_length;
    if (usb_scsi_rw_cdb(cdb, &cdb_length, lba, count, write) != 0) {
        ehci_free_request(req);
        ehci_bot_leave(dev);
        return -1;
    }
    uint32_t tag = atomic_inc_return(&hc->next_tag);
    usb_bot_make_cbw(req->bulk.cbw, tag, count * dev->block_size, 0, !write,
                     cdb, cdb_length);

    // 加入队列并等待
    if (ehci_enqueue_request(hc, req) != 0) {
        ehci_free_request(req);
        ehci_bot_leave(dev);
        return -1;
    }

    sleep_on_locked(&req->wq);

    int status = ehci_bot_finish_locked(dev, req);
    ehci_free_request(req);
    ehci_bot_leave(dev);
    return status;
}

static int ehci_build_request(ehci_request_t *req) {
    if (req->type == EHCI_REQ_BULK_CSW) {
        ehci_device_t *dev = req->dev;
        if (!dev || !dev->qh_bulk_in) return -1;
        uint64_t phy_mem = alloc_n_pages_4k_dma32(1);
        if (!phy_mem) return -1;
        struct ehci_qtd *csw = easy_phy2linear(phy_mem);
        memset(csw, 0, 4096);
        csw->next_qtd = csw->alt_next_qtd = EHCI_PTR_TERM;
        csw->token = EHCI_BUILD_TOKEN(USB_BOT_CSW_LENGTH, 0,
                                      dev->bulk_in_toggle, EHCI_PID_IN, 3);
        csw->buffer[0] = (uint32_t)mem_linear2phy_get(
            (uint64_t)req->bulk.csw, (uint64_t)vir_ptable4);
        req->page_num = 1;
        req->qtd_head = csw;
        req->bulk.phase = 2;
        req->bulk.phase_info[2].head = csw;
        req->bulk.phase_info[2].last = csw;
        req->bulk.phase_info[2].qh = dev->qh_bulk_in;
        req->bulk.phase_info[2].qh_phy = dev->qh_bulk_in_phy;
        clflush(csw);
        clflush_range(req->bulk.csw, USB_BOT_CSW_LENGTH);
        return 0;
    }
    if (req->type == EHCI_REQ_CONTROL) {
        struct ehci_device *dev = req->dev;
        struct ehci_controller *hc = req->hc;

        // 获取该请求使用的控制端点 QH
        struct ehci_qh *qh;
        uint32_t qh_phy;
        if (dev) {
            qh = dev->qh_control;                 // 设备已有控制 QH
            qh_phy = dev->qh_control_phy;         // 物理地址
        } else {
            qh = hc->default_control_qh;           // 地址 0 阶段使用默认 QH
            qh_phy = hc->default_control_qh_phy;
        }
        if (!qh) return -1;

        int len = req->control.data_len;
        if (len < 0 || len > USB_CONFIG_MAX_LENGTH ||
            (len && !req->control.data)) return -1;

        // 分配一页物理连续内存（4KB）存放 qTD 链
        uint64_t phy_mem = alloc_n_pages_4k_dma32(1);
        if (!phy_mem) return -1;
        uint64_t vir_mem = (uint64_t)easy_phy2linear(phy_mem);
        memset((void *)vir_mem, 0, 4096);
        req->qtd_head = (struct ehci_qtd *)vir_mem;
        req->page_num = 1;

        // qTD 链布局：setup, data (if any), status
        struct ehci_qtd *qtd_setup = (struct ehci_qtd *)vir_mem;
        struct ehci_qtd *qtd_data = NULL;
        struct ehci_qtd *qtd_status;

        int offset = sizeof(ehci_qtd_t);
        if (len > 0) {
            qtd_data = (struct ehci_qtd *)(vir_mem + offset);
            offset += sizeof(ehci_qtd_t);
        }
        qtd_status = (struct ehci_qtd *)(vir_mem + offset);

        // ---- 1. 设置阶段 qTD ----
        // 令牌：长度 8，toggle=0，PID=SETUP，错误计数=3
        qtd_setup->token = EHCI_BUILD_TOKEN(8, 0, 0, EHCI_PID_SETUP, 3);
        // 缓冲区：setup 包在 request 结构中的物理地址
        if (ehci_map_control_buffer(qtd_setup, (uint64_t)req->control.setup,
                                    8, (uint64_t)vir_ptable4) != 0) {
            return -1;
        }
        // 其余 buffer 保持 0
        // 链接：指向下一个 qTD（若有数据则指向 data，否则指向 status）
        qtd_setup->next_qtd = (uint32_t)(phy_mem + sizeof(ehci_qtd_t));
        qtd_setup->alt_next_qtd = EHCI_PTR_TERM;

        // ---- 2. 数据阶段 qTD（如果有） ----
        if (len > 0) {
            uint8_t pid = req->control.dir ? EHCI_PID_IN : EHCI_PID_OUT;
            qtd_data->token = EHCI_BUILD_TOKEN(len, 0, 1, pid, 3);
            req->control.dma_phy = alloc_n_pages_4k_dma32(1);
            if (!req->control.dma_phy) return -1;
            void *dma = easy_phy2linear(req->control.dma_phy);
            if (req->control.dir)
                memset(dma, 0, len);
            else
                memcpy(dma, req->control.data, len);
            if (ehci_map_control_buffer(qtd_data, (uint64_t)dma,
                                        len, (uint64_t)vir_ptable4) != 0) {
                return -1;
            }
            clflush_range(dma, len);
            /* On an IN short packet, proceed to the control status stage. */
            qtd_data->alt_next_qtd = req->control.dir ?
                                      (uint32_t)(phy_mem + offset) : EHCI_PTR_TERM;
            qtd_data->next_qtd = (uint32_t)(phy_mem + offset); // 指向 status
        }
        // ---- 3. 状态阶段 qTD ----full descriptor
        uint8_t status_pid;
        if (len == 0) {
            // 无数据阶段，状态为 IN
            status_pid = EHCI_PID_IN;
        } else {
            // 状态阶段方向与数据阶段相反
            status_pid = req->control.dir ? EHCI_PID_OUT : EHCI_PID_IN;
        }
        qtd_status->token = EHCI_BUILD_TOKEN(0, 0, 1, status_pid, 3);
        qtd_status->buffer[0] = 0;
        qtd_status->next_qtd = EHCI_PTR_TERM;   // 终止
        qtd_status->alt_next_qtd = EHCI_PTR_TERM;

        // ---- 记录请求信息 ----
        req->qtd_head = qtd_setup;
        req->qtd_last = qtd_status;//qtd_setup;//
        req->page_num = 1;
        req->qh = qh;
        req->qh_phy = qh_phy;

        clflush(qtd_setup);
        if (len > 0)
            clflush(qtd_data);
        clflush(qtd_status);
        clflush_range(req->control.setup, 8);

        return 0;
    }
    else if (req->type == EHCI_REQ_BULK) {
        if (!req->dev) return -1;
        ehci_device_t *dev = (ehci_device_t*)req->dev;

        // 计算数据长度
        int data_len;
        if (req->bulk.count) {
            if (!dev->block_size ||
                req->bulk.count > EHCI_RW_CHUNK_BYTES / dev->block_size)
                return -1;
            data_len = req->bulk.count * dev->block_size;
        } else {
            data_len = (int)req->bulk.data_len;        // SCSI 命令
        }
        if (data_len < 0 || data_len > EHCI_RW_CHUNK_BYTES ||
            (data_len && !req->bulk.buffer)) return -1;
        int dir = req->bulk.write ? 0 : 1;              // 0=OUT (主机到设备), 1=IN (设备到主机)
        req->bulk.data_expected_bytes = data_len;
        req->bulk.data_actual_bytes = 0;
        req->bulk.data_accounted = data_len == 0;
        int max_packet = dir ? dev->bulk_in_packet : dev->bulk_out_packet;
        if (max_packet <= 0 || max_packet > 512) return -1;
        int remaining = data_len;

        // 计算所需数据包数量及总 qTD 数
        int data_packet_count = (remaining + max_packet - 1) / max_packet;
        int short_stop = dir && data_packet_count;
        int total_qtd = 1 + data_packet_count + 1 + short_stop;
        // CBW + DATA + CSW + (Bulk IN short-packet stop)
        int total_size = total_qtd * sizeof(ehci_qtd_t);
        req->page_num = (total_size + 4095) / 4096;      // 所需页数

        // 分配物理连续页，并获取虚拟地址
        uint64_t phy_mem = alloc_n_pages_4k_dma32(req->page_num);
        if (!phy_mem) return -1;
        uint64_t vir_mem = (uint64_t)easy_phy2linear(phy_mem);
        memset((void*)vir_mem, 0, req->page_num << 12);
        req->qtd_head = (struct ehci_qtd *)vir_mem;
        if (data_len && ehci_data_uses_high_memory(
                (uint64_t)req->bulk.buffer, req->bulk.cr3, data_len)) {
            req->bulk.dma_pages = (data_len + 4095) / 4096;
            req->bulk.dma_phy = alloc_n_pages_4k_dma32(req->bulk.dma_pages);
            if (!req->bulk.dma_phy) return -1;
            void *dma = easy_phy2linear(req->bulk.dma_phy);
            if (req->bulk.write)
                ehci_copy_data((uint64_t)req->bulk.buffer, req->bulk.cr3,
                               dma, data_len, false);
            else
                memset(dma, 0, data_len);
            clflush_range(dma, data_len);
        }

        int offset = 0;  // 当前 qTD 在内存中的偏移（字节）

        // ---------- 1. CBW 阶段 ----------
        struct ehci_qtd *qtd_cbw = (struct ehci_qtd*)(vir_mem + offset);
        memset(qtd_cbw, 0, sizeof(struct ehci_qtd));
        qtd_cbw->next_qtd = qtd_cbw->alt_next_qtd = EHCI_PTR_TERM;
        qtd_cbw->token = EHCI_BUILD_TOKEN(31, 0, dev->bulk_out_toggle,
                                          EHCI_PID_OUT, 3);
        qtd_cbw->buffer[0] = (uint32_t)mem_linear2phy_get((uint64_t)req->bulk.cbw, (uint64_t)vir_ptable4);
        req->bulk.phase_info[0].head = qtd_cbw;
        req->bulk.phase_info[0].last = qtd_cbw;
        req->bulk.phase_info[0].qh = dev->qh_bulk_out;              // CBW 使用 bulk out 端点
        req->bulk.phase_info[0].qh_phy = dev->qh_bulk_out_phy;
        offset += sizeof(ehci_qtd_t);

        // ---------- 2. DATA 阶段（可能多个 qTD） ----------
        bool toggle = dir ? dev->bulk_in_toggle : dev->bulk_out_toggle;
        uint8_t pid = dir ? EHCI_PID_IN : EHCI_PID_OUT;
        uint64_t data_va = req->bulk.dma_phy ?
                           (uint64_t)easy_phy2linear(req->bulk.dma_phy) :
                           (uint64_t)req->bulk.buffer;
        uint64_t data_cr3 = req->bulk.dma_phy ?
                            (uint64_t)vir_ptable4 : req->bulk.cr3;
        uint32_t data_remaining = data_len;

        struct ehci_qtd *first_data = NULL;
        struct ehci_qtd *last_data = NULL;
        for (int i = 0; i < data_packet_count; i++) {
            int chunk = ((int)data_remaining > max_packet) ? max_packet : (int)data_remaining;
            struct ehci_qtd *qtd_data = (struct ehci_qtd*)(vir_mem + offset);
            memset(qtd_data, 0, sizeof(struct ehci_qtd));
            qtd_data->token = EHCI_BUILD_TOKEN(chunk, 0, toggle, pid, 3);
            // 一个 USB 包也可能从物理页尾跨到下一页；qTD 的第二个
            // buffer 指针必须指向下一页的实际物理地址。
            uint64_t data_pa, next_pa;
            int first_len = ehci_map_data_packet(qtd_data, data_va,
                                                 chunk, data_cr3,
                                                 &data_pa, &next_pa);
            if (first_len < 0) return -1;
            clflush_range(easy_phy2linear(data_pa), first_len);
            if (first_len < chunk) {
                clflush_range(easy_phy2linear(next_pa), chunk - first_len);
            }
            qtd_data->next_qtd = EHCI_PTR_TERM;
            qtd_data->alt_next_qtd = short_stop ?
                (uint32_t)(phy_mem +
                           (1 + data_packet_count + 1) * sizeof(ehci_qtd_t)) :
                EHCI_PTR_TERM;

            if (!first_data) first_data = qtd_data;
            else last_data->next_qtd = (uint32_t)(phy_mem + offset); // 上一块指向当前块

            last_data = qtd_data;
            data_remaining -= chunk;
            data_va += chunk;
            toggle = !toggle;                                       // 翻转 toggle
            offset += sizeof(ehci_qtd_t);
        }
        req->bulk.phase_info[1].head = first_data;
        req->bulk.phase_info[1].last = last_data;
        req->bulk.phase_info[1].qh = dir ? dev->qh_bulk_in : dev->qh_bulk_out;
        req->bulk.phase_info[1].qh_phy = dir ? dev->qh_bulk_in_phy : dev->qh_bulk_out_phy;

        // ---------- 3. CSW 阶段 ----------
        struct ehci_qtd *qtd_csw = (struct ehci_qtd*)(vir_mem + offset);
        memset(qtd_csw, 0, sizeof(struct ehci_qtd));
        qtd_csw->next_qtd = qtd_csw->alt_next_qtd = EHCI_PTR_TERM;
        qtd_csw->token = EHCI_BUILD_TOKEN(13, 0, dev->bulk_in_toggle,
                                          EHCI_PID_IN, 3);
        qtd_csw->buffer[0] = (uint32_t)mem_linear2phy_get((uint64_t)req->bulk.csw, (uint64_t)vir_ptable4);
        req->bulk.phase_info[2].head = qtd_csw;
        req->bulk.phase_info[2].last = qtd_csw;
        req->bulk.phase_info[2].qh = dev->qh_bulk_in;               // CSW 总是使用 bulk in 端点
        req->bulk.phase_info[2].qh_phy = dev->qh_bulk_in_phy;
        offset += sizeof(ehci_qtd_t);

        if (short_stop) {
            /* An inactive qTD makes the HC leave this QH after a short IN.
             * A terminated alternate pointer would follow next_qtd. */
            struct ehci_qtd *stop = (struct ehci_qtd *)(vir_mem + offset);
            stop->next_qtd = stop->alt_next_qtd = EHCI_PTR_TERM;
        }

        // 初始化阶段为 0 (CBW)
        req->bulk.phase = 0;
        req->qtd_head = qtd_cbw;
        clflush_range(qtd_cbw,req->page_num << 12);
        clflush(req->bulk.cbw);
        return 0;
    }
    return -1;
}

// 假设你的 pcie_addr 包含了 bus, dev, func 信息
UNUSED static void debug_print_pci_status(uint64_t pcie_addr) {
    // 读取 Offset 0x04 (Command & Status)
    uint32_t cmd_status = read_pcie(MAKE_PCIE_ADDR_1(pcie_addr, 0, 0x04));
    
    uint16_t command = cmd_status & 0xFFFF;
    uint16_t status = (cmd_status >> 16) & 0xFFFF;

    wb_printf("--- PCI Debug Info ---\n");
    wb_printf("PCI Addr: %x, Cmd_Status Raw: %x\n", (uint32_t)pcie_addr, cmd_status);
    
    // 检查权限
    wb_printf("Command: %x (BusMaster: %s, MemSpace: %s)\n", 
              command, 
              (command & 0x04) ? "ON" : "OFF", 
              (command & 0x02) ? "ON" : "OFF");

    // 检查 PCI 错误位 (Status Register)
    wb_printf("Status: %x [", status);
    if (status & (1 << 15)) wb_printf("Detected-Parity-Error ");
    if (status & (1 << 14)) wb_printf("Signaled-System-Error ");
    if (status & (1 << 13)) wb_printf("Received-Master-Abort ");
    if (status & (1 << 12)) wb_printf("Received-Target-Abort ");
    if (status & (1 << 11)) wb_printf("Signaled-Target-Abort ");
    if (status & (1 << 8))  wb_printf("Master-Data-Parity ");
    wb_printf("]\n");

    // 额外检查：EHCI 特有的寄存器是否反映了 HSE
    // 这里的 hc->reg_base 是你的 EHCI 映射地址
    // uint32_t usbsts = ehci_read32(hc, EHCI_USBSTS);
    // wb_printf("EHCI USBSTS: %x\n", usbsts);
}

/* qTDs within a phase are allocated consecutively, in traversal order. */
static int ehci_phase_progress(const struct ehci_qtd *head,
                               const struct ehci_qtd *last,
                               uint32_t *error_token)
{
    if (error_token) *error_token = 0;
    for (const struct ehci_qtd *qtd = head; qtd <= last; qtd++) {
        uint32_t token = qtd->token;
        if (!(token & EHCI_QTD_ACTIVE) && (token & EHCI_QTD_FATAL)) {
            if (error_token) *error_token = token;
            return -1;
        }
    }
    return (last->token & EHCI_QTD_ACTIVE) ? 0 : 1;
}

/* The inactive alternate target ends a short Bulk IN with later data qTDs
 * still active. Detect it before waiting for the data-chain tail. */
static int ehci_bulk_in_short(const struct ehci_qtd *head,
                              const struct ehci_qtd *last)
{
    for (const struct ehci_qtd *qtd = head; qtd <= last; qtd++) {
        uint32_t token = qtd->token;
        if (!(token & (EHCI_QTD_ACTIVE | EHCI_QTD_FATAL)) &&
            (token & EHCI_QTD_LENGTH_MASK))
            return 1;
    }
    return 0;
}

/* Every DATA qTD describes one packet. Its committed byte count is enough
 * to bound the number of bytes a later CSW may claim as relevant. */
static int ehci_bulk_account_data(ehci_request_t *req)
{
    if (!req->dev || !req->bulk.phase_info[1].head ||
        !req->bulk.phase_info[1].last) return -1;
    uint32_t max_packet = req->bulk.write ? req->dev->bulk_out_packet :
                                            req->dev->bulk_in_packet;
    if (!max_packet) return -1;
    uint32_t planned = req->bulk.data_expected_bytes;
    uint32_t actual = 0;
    for (struct ehci_qtd *qtd = req->bulk.phase_info[1].head;
         qtd <= req->bulk.phase_info[1].last; qtd++) {
        if (!planned) return -1;
        uint32_t chunk = planned > max_packet ? max_packet : planned;
        uint32_t token = qtd->token;
        if (token & (EHCI_QTD_ACTIVE | EHCI_QTD_FATAL)) break;
        uint32_t left = (token & EHCI_QTD_LENGTH_MASK) >> 16;
        if (left > chunk) return -1;
        actual += chunk - left;
        planned -= chunk;
        if (left) break;
    }
    req->bulk.data_actual_bytes = actual;
    req->bulk.data_accounted = 1;
    return 0;
}

/* The data qTD is immediately after setup; hardware leaves bytes remaining. */
static int ehci_control_actual_length(const ehci_request_t *req)
{
    if (!req->control.data_len)
        return 0;
    const struct ehci_qtd *data = req->qtd_head + 1;
    uint32_t token = data->token;
    uint32_t remaining = (token >> 16) & 0x7fff;
    if ((token & (EHCI_QTD_ACTIVE | EHCI_QTD_FATAL)) ||
        remaining > (uint32_t)req->control.data_len)
        return -1;
    return req->control.data_len - remaining;
}

enum {
    EHCI_BULK_SWITCH_STOPPING = 1,
    EHCI_BULK_SWITCH_STARTING = 2,
};

/* DTC=1 loads each qTD's DT. Each data qTD here describes one USB packet. */
static void ehci_bulk_phase_set_toggle(ehci_request_t *req, int phase,
                                        uint8_t next_toggle)
{
    struct ehci_qtd *head = req->bulk.phase_info[phase].head;
    struct ehci_qtd *last = req->bulk.phase_info[phase].last;
    for (struct ehci_qtd *qtd = head; qtd <= last; qtd++) {
        qtd->token = (qtd->token & ~EHCI_QTD_TOGGLE) |
                     (next_toggle ? EHCI_QTD_TOGGLE : 0);
        clflush(qtd);
        next_toggle ^= 1;
    }
}

/* An IN short packet leaves later data qTDs active. Count only completed
 * one-packet qTDs, so neither the planned length nor QH overlay is needed. */
static int ehci_bulk_phase_next_toggle(ehci_request_t *req, int phase,
                                        uint8_t initial_toggle)
{
    struct ehci_qtd *head = req->bulk.phase_info[phase].head;
    struct ehci_qtd *last = req->bulk.phase_info[phase].last;
    if (!head || !last) return -1;
    int next_toggle = initial_toggle;
    int completed = 0;
    for (struct ehci_qtd *qtd = head; qtd <= last; qtd++) {
        uint32_t token = qtd->token;
        if (token & EHCI_QTD_ACTIVE) break;
        if (token & EHCI_QTD_FATAL) return -1;
        next_toggle ^= 1;
        completed++;
    }
    return completed ? next_toggle : -1;
}

/* Called only after the asynchronous schedule has stopped owning this QH. */
static void ehci_bulk_retire_toggle(ehci_request_t *req)
{
    if (req->status != 0 || req->bulk.phase != 2 || !req->dev) return;
    int next = ehci_bulk_phase_next_toggle(req, 2,
                                            req->dev->bulk_in_toggle);
    if (next >= 0)
        req->dev->bulk_in_toggle = next;
}

/* 0: waiting for ASE/ASS, 1: next phase ready, -1: bad request,
 * -2: controller did not acknowledge the schedule transition. */
static int ehci_bulk_phase_transition(struct ehci_controller *hc,
                                       ehci_request_t *req, uint64_t now)
{
    uint32_t op_base = hc->cap_length;
    uint32_t cmd = ehci_read32(hc, op_base + EHCI_USBCMD);
    uint32_t status = ehci_read32(hc, op_base + EHCI_USBSTS);
    if (req->bulk.phase_switching == EHCI_BULK_SWITCH_STARTING) {
        if ((cmd & EHCI_CMD_ASE) && (status & EHCI_STS_ASS)) {
            req->bulk.phase_switching = 0;
            return 1;
        }
        if (usb_hcd_timed_out(req->bulk.phase_switch_started_ticks, now,
                              USB_HCD_RETIRE_TIMEOUT_SECONDS * 1000000000ULL))
            return -2;
        if (!(cmd & EHCI_CMD_ASE))
            ehci_write32(hc, op_base + EHCI_USBCMD, cmd | EHCI_CMD_ASE);
        return 0;
    }
    if (req->bulk.phase_switching != EHCI_BULK_SWITCH_STOPPING) return -1;
    if ((cmd & EHCI_CMD_ASE) || (status & EHCI_STS_ASS)) {
        if (usb_hcd_timed_out(req->bulk.phase_switch_started_ticks, now,
                              USB_HCD_RETIRE_TIMEOUT_SECONDS * 1000000000ULL))
            return -2;
        if (cmd & EHCI_CMD_ASE)
            ehci_write32(hc, op_base + EHCI_USBCMD, cmd & ~EHCI_CMD_ASE);
        return 0;
    }

    /* ASS is clear: the HC no longer owns the old or new QH. */
    int phase = req->bulk.phase;
    if (phase < 0 || phase >= 2) return -1;
    int next_phase = phase == 0 && !req->bulk.phase_info[1].head ?
                     2 : phase + 1;
    struct ehci_qh *old_qh = req->bulk.phase_info[phase].qh;
    struct ehci_qh *next_qh = req->bulk.phase_info[next_phase].qh;
    struct ehci_qtd *next_qtd = req->bulk.phase_info[next_phase].head;
    if (!req->dev || !old_qh || !next_qh || !next_qtd ||
        (old_qh->token & EHCI_QTD_FATAL)) return -1;
    uint64_t next_phy = mem_linear2phy_get((uint64_t)next_qtd,
                                            (uint64_t)vir_ptable4);
    if ((next_phy & 31) || next_phy > UINT32_MAX) return -1;
    /* Keep IN and OUT independent, including commands without a data phase. */
    int old_toggle;
    if (old_qh == req->dev->qh_bulk_in)
        old_toggle = ehci_bulk_phase_next_toggle(req, phase,
                                                 req->dev->bulk_in_toggle);
    else if (old_qh == req->dev->qh_bulk_out)
        old_toggle = ehci_bulk_phase_next_toggle(req, phase,
                                                 req->dev->bulk_out_toggle);
    else
        return -1;
    if (old_toggle < 0) return -1;
    if (old_qh == req->dev->qh_bulk_in)
        req->dev->bulk_in_toggle = old_toggle;
    else
        req->dev->bulk_out_toggle = old_toggle;
    uint8_t next_toggle = next_qh == req->dev->qh_bulk_in ?
                          req->dev->bulk_in_toggle :
                          next_qh == req->dev->qh_bulk_out ?
                          req->dev->bulk_out_toggle : 2;
    if (next_toggle > 1) return -1;
    ehci_bulk_phase_set_toggle(req, next_phase, next_toggle);
    ehci_reset_qh_overlay(old_qh);
    if (next_qh != old_qh)
        ehci_reset_qh_overlay(next_qh);
    next_qh->next_qtd = (uint32_t)next_phy;
    clflush(next_qh);
    req->bulk.phase = next_phase;
    req->bulk.phase_switching = EHCI_BULK_SWITCH_STARTING;
    req->bulk.phase_switch_started_ticks = now;
    ehci_write32(hc, op_base + EHCI_USBCMD, cmd | EHCI_CMD_ASE);
    return 0;
}

/* Caller holds hc->lock. Do not release active qTDs before HCHalted. */
static int ehci_fail_controller(struct ehci_controller *hc, uint64_t now)
{
    int first_failure = !hc->failed;
    hc->failed = 1;
    if (first_failure) {
        uint32_t reg = hc->cap_length + EHCI_USBCMD;
        uint32_t cmd = ehci_read32(hc, reg);
        ehci_write32(hc, reg, cmd & ~EHCI_CMD_RUN);
    }
    if (hc->active_req) {
        ehci_request_t *req = hc->active_req;
        hc->active_req = NULL;
        req->status = -1;
        req->error_token = 0;
        hc->retiring_req = req;
        hc->retire_started_ticks = now;
    }
    if (hc->retiring_req) {
        hc->retiring_req->status = -1;
        hc->retiring_req->error_token = 0;
    }

    while (!list_empty(&hc->req_queue)) {
        list_head_t *first = hc->req_queue.next;
        list_del_init(first);
        ehci_request_t *req = container_of(first, ehci_request_t, list);
        req->status = -1;
        req->error_token = 0;
        req->finished = 1;
        wake_up_all(&req->wq);
    }
    return first_failure;
}

void ehci_kernel_thread(void) {
    while (1) {
        struct ehci_controller *hc;
        bool active_any = false;
        list_for_each_entry(hc, &ehci_controllers, ehci_controller_list) {
            spin_lock(&hc->lock);
            uint32_t op_base = hc->cap_length;
            uint64_t now = hpet_time_ns();
            uint32_t controller_status = ehci_read32(hc, op_base + EHCI_USBSTS);
            uint32_t controller_cmd = ehci_read32(hc, op_base + EHCI_USBCMD);
            int retire_ready = hc->retiring_req &&
                               !(controller_cmd & EHCI_CMD_ASE) &&
                               !(controller_status & EHCI_STS_ASS);
            uint32_t active_qtd_token = hc->active_req &&
                    hc->active_req->qtd_head ? hc->active_req->qtd_head->token : 0;
            uint32_t active_qh_token = hc->active_req &&
                    hc->active_req->qh ? hc->active_req->qh->token : 0;
            int report_failure = 0;
            const char *failure_cause = NULL;
            if (controller_status & (EHCI_STS_SYSERR | EHCI_STS_HALTED)) {
                failure_cause = "controller status";
                report_failure = ehci_fail_controller(hc, now);
            } else if (hc->retiring_req && !retire_ready &&
                     usb_hcd_timed_out(hc->retire_started_ticks, now,
                                       USB_HCD_RETIRE_TIMEOUT_SECONDS * 1000000000ULL)) {
                failure_cause = "schedule retirement timeout";
                report_failure = ehci_fail_controller(hc, now);
            }
            if (hc->failed && !list_empty(&hc->req_queue))
                ehci_fail_controller(hc, now);

            if (hc->retiring_req) {
                uint32_t cmd = ehci_read32(hc, op_base + EHCI_USBCMD);
                uint32_t status = ehci_read32(hc, op_base + EHCI_USBSTS);
                if (!hc->failed &&
                    (cmd & EHCI_CMD_ASE) && (status & EHCI_STS_ASS)) {
                    ehci_write32(hc, op_base + EHCI_USBCMD,
                                 cmd & ~EHCI_CMD_ASE);
                } else if ((hc->failed && (status & EHCI_STS_HALTED)) ||
                           (!hc->failed && !(cmd & EHCI_CMD_ASE) &&
                            !(status & EHCI_STS_ASS))) {
                    ehci_request_t *retired = hc->retiring_req;
                    hc->retiring_req = NULL;
                    if (retired->type == EHCI_REQ_CONTROL) {
                        if (retired->qh)
                            ehci_reset_qh_overlay(retired->qh);
                    } else {
                        if (!hc->failed)
                            ehci_bulk_retire_toggle(retired);
                        for (int i = 0; i < 3; i++) {
                            struct ehci_qh *qh = retired->bulk.phase_info[i].qh;
                            if (qh) ehci_reset_qh_overlay(qh);
                        }
                    }
                    ehci_release_request_dma(retired, retired->status == 0);
                    free_n_pages_4k(retired->page_num,
                                    (uint64_t)easy_linear2phy(retired->qtd_head));
                    retired->finished = 1;
                    wake_up_all(&retired->wq);
                    if (!hc->failed)
                        ehci_write32(hc, op_base + EHCI_USBCMD,
                                     cmd | EHCI_CMD_ASE);
                }
            }
            if (hc->active_req) {
                ehci_request_t *req = hc->active_req;
                int complete = 0;
                if (usb_hcd_timed_out(req->started_ticks, now,
                                      USB_HCD_REQUEST_TIMEOUT_SECONDS * 1000000000ULL)) {
                    failure_cause = "request timeout";
                    report_failure = ehci_fail_controller(hc, now);
                }
                if (!hc->active_req)
                    goto ehci_request_done;
                if (req->type == EHCI_REQ_BULK && req->bulk.phase_switching) {
                    int switched = ehci_bulk_phase_transition(hc, req, now);
                    if (switched == -2) {
                        failure_cause = "bulk phase transition";
                        report_failure = ehci_fail_controller(hc, now);
                    } else if (switched == -1) {
                        req->status = -1;
                        hc->active_req = NULL;
                        hc->retiring_req = req;
                        hc->retire_started_ticks = now;
                    }
                    goto ehci_request_done;
                }
                if (req->type == EHCI_REQ_CONTROL) {
                    // 控制传输：检查最后一个 qTD
                    struct ehci_qtd *last = req->qtd_last;
                    int progress = ehci_phase_progress(req->qtd_head, last,
                                                        &req->error_token);
                    if (progress != 0) {
                        int actual = progress < 0 ? -1 :
                                     ehci_control_actual_length(req);
                        req->status = actual < 0 ? -1 : 0;
                        if (actual >= 0)
                            req->control.actual_length = actual;
                        complete = 1;
                    }
                } else { // EHCI_REQ_BULK
                    int phase = req->bulk.phase;
                    if (phase < 3) {
                        struct ehci_qtd *last = req->bulk.phase_info[phase].last;
                        int progress = ehci_phase_progress(
                            req->bulk.phase_info[phase].head, last,
                            &req->error_token);
                        int short_in = phase == 1 && !req->bulk.write &&
                            progress >= 0 &&
                            ehci_bulk_in_short(req->bulk.phase_info[phase].head,
                                               last);
                        if (progress != 0 || short_in) {
                            if (phase == 1 &&
                                ehci_bulk_account_data(req) != 0) {
                                req->status = -1;
                                complete = 1;
                            } else if (progress < 0) {
                                req->status = -1;
                                complete = 1;
                            } else if (phase == 2) {
                                uint32_t remaining = (last->token >> 16) & 0x7fff;
                                req->bulk.csw_actual_length =
                                    remaining <= USB_BOT_CSW_LENGTH ?
                                    USB_BOT_CSW_LENGTH - remaining : 0;
                                req->status = 0;
                                complete = 1;
                            } else {
                                req->bulk.phase_switching =
                                    EHCI_BULK_SWITCH_STOPPING;
                                req->bulk.phase_switch_started_ticks = now;
                                uint32_t cmd = ehci_read32(hc,
                                                            op_base + EHCI_USBCMD);
                                ehci_write32(hc, op_base + EHCI_USBCMD,
                                             cmd & ~EHCI_CMD_ASE);
                                goto ehci_request_done;
                            }
                        }
                    }
                }

                if (complete) {
                    hc->active_req = NULL;
                    hc->retiring_req = req;
                    hc->retire_started_ticks = now;
                }
            }

ehci_request_done:

            // 如果没有活动请求，从队列中取出下一个
            uint32_t cmd = ehci_read32(hc, op_base + EHCI_USBCMD);
            uint32_t status = ehci_read32(hc, op_base + EHCI_USBSTS);
            if (!hc->failed && !hc->active_req && !hc->retiring_req &&
                (cmd & EHCI_CMD_ASE) && (status & EHCI_STS_ASS) &&
                !list_empty(&hc->req_queue)) {
                list_head_t *first = hc->req_queue.next;
                list_del_init(first);
                ehci_request_t *req = container_of(first, ehci_request_t, list);

                if (ehci_build_request(req) == 0) {
                    if (req->type == EHCI_REQ_CONTROL) {
                        uint32_t qtd_head_phy = (uint64_t)easy_linear2phy(req->qtd_head);
                        if (req->qh) {
                            req->qh->alt_qtd = EHCI_PTR_TERM;
                            req->qh->current_qtd = 0;
                            req->qh->next_qtd = qtd_head_phy;
                            clflush(req->qh);
                            hc->active_req = req;
                            req->started_ticks = now;
                        } else {
                            goto fail;
                        }
                    } else { // 批量
                        int phase = req->type == EHCI_REQ_BULK_CSW ? 2 : 0;
                        if (req->bulk.phase_info[phase].qh &&
                            req->bulk.phase_info[phase].head) {
                            uint32_t head_phy = (uint32_t)mem_linear2phy_get((uint64_t)req->bulk.phase_info[phase].head, (uint64_t)vir_ptable4);
                            req->bulk.phase_info[phase].qh->alt_qtd = EHCI_PTR_TERM;
                            req->bulk.phase_info[phase].qh->current_qtd = 0;
                            req->bulk.phase_info[phase].qh->next_qtd = head_phy;
                            clflush(req->bulk.phase_info[phase].qh);
                            hc->active_req = req;
                            req->started_ticks = now;
                        } else {
                            goto fail;
                        }
                    }
                } else {
                fail:
                    // 构建失败或缺少 QH
                    ehci_release_request_dma(req, false);
                    if (req->qtd_head && req->page_num)
                        free_n_pages_4k(req->page_num,
                            (uint64_t)easy_linear2phy(req->qtd_head));
                    req->finished = 1;
                    req->status = -1;
                    wake_up_all(&req->wq);
                }
            }
            active_any |= hc->active_req || hc->retiring_req ||
                          !list_empty(&hc->req_queue);
            spin_unlock(&hc->lock);
            if (report_failure) {
                wb_printf("[ EHCI  ] controller failed (%s): USBSTS %#x USBCMD %#x; waiting for HCHalted before DMA reclaim\n",
                          failure_cause ? failure_cause : "unknown",
                          controller_status,
                          ehci_read32(hc, op_base + EHCI_USBCMD));
                wb_printf("[ EHCI  ] %u:%u:%u PCI cmd/status %#x async %#x period %#x segment %#x QH %#lx qTD %#x overlay %#x\n",
                          hc->bus, hc->dev, hc->func,
                          read_pcie(MAKE_PCIE_ADDR_1(
                              MAKE_PCIE_ADDR(hc->bus, hc->dev, hc->func, 0),
                              0, STATUS_COMMAND)),
                          ehci_read32(hc, op_base + EHCI_ASYNCLISTADDR),
                          ehci_read32(hc, op_base + EHCI_PERIODICLISTBASE),
                          ehci_read32(hc, op_base + EHCI_CTRLDSSEGMENT),
                          hc->async_dummy_qh_phy, active_qtd_token,
                          active_qh_token);
            }
        }
        /* Poll an active transfer promptly, but do not wake an idle CPU
         * every millisecond while no request is outstanding. */
        (void)sys_sleep_ms(active_any ? 5 : 20);
    }
}
