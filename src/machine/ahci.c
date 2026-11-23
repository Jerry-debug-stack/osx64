#include "const.h"
#include "machine/pcie/pcie.h"
#include "machine/pcie/pcie_type0.h"
#include "machine/disk/ahci.h"
#include "machine/disk/diskoperation.h"
#include "machine/disk/disk_hard_ops.h"
#include "fs/block.h"
#include "view/view.h"
#include "mm/mm.h"
#include "lib/string.h"
#include "lib/timer.h"
#include "machine/apic.h"
#include "machine/cpu.h"
#include "lib/io.h"

extern GLOBAL_CPU *cpus;

static int check_type(hba_port_t *port);
static int start_cmd(hba_port_t *port);
static int stop_cmd(hba_port_t *port);
static int init_command_fis_list(ahci_device_t *dev);
static int ahci_wait_identify(hba_port_t *port);
static void ahci_discard_device(ahci_device_t *dev);
int ahci_send(hba_port_t *port, uint64_t lba48, uint32_t count, void *buf,
              uint8_t command, uint32_t sector_bytes, int slot,
              const hba_prdt_entry_t *prdt, uint16_t prdtl);
static int ahci_prepare_prdt(hba_prdt_entry_t *prdt, uint16_t *prdtl,
                             void *buf, uint32_t count, uint32_t sector_bytes,
                             uint64_t cr3);
static int ahci_available_slot(ahci_device_t *dev, bool flush);
static int ahci_issue_locked(ahci_device_t *dev, ahci_request_t *req, int slot);
static void ahci_collect_completed_locked(ahci_device_t *dev, uint32_t issued);
static void ahci_refill_locked(ahci_device_t *dev);
static void ahci_wake_completed_locked(ahci_device_t *dev);
static void ahci_wake_completed_irq_locked(ahci_device_t *dev);
int find_cmdslot(hba_port_t *port);
uint64_t ahci_device_uid(ahci_identify_t *data);
static int ahci_register_block_device(ahci_device_t *adev);
static ahci_manager_t ahci_mgr;
static hba_mem_t *ahci_hbas[8];
static uint8_t ahci_hba_count;
extern uint64_t *vir_ptable4;

#define AHCI_PRDT_ENTRIES 8
#define AHCI_PRDT_BYTES (AHCI_PRDT_ENTRIES * 4096)
#define AHCI_PORT_FATAL_IS (HBA_PxIS_TFES | HBA_PxIS_HBFS | HBA_PxIS_HBDS | HBA_PxIS_IFS)
#define AHCI_RECOVERY_POLL_US 100
#define AHCI_RECOVERY_POLLS 10000
#define AHCI_IDENTIFY_POLLS 100000
#define AHCI_REQUEST_TIMEOUT_NS UINT64_C(15000000000)
#define AHCI_QUEUE_RECHECK_NS UINT64_C(1000000000)
#define AHCI_REQUEST_ATTEMPTS 2
#define AHCI_PORT_IRQS ((1U << 0) | AHCI_PORT_FATAL_IS)
#define AHCI_PORT_PIO_IRQ (1U << 1)

/* The IRQ reuses completed slots from prebuilt PRDTs and tries to wake their
 * callers. Contended scheduler locks and error recovery fall back to worker. */
static void ahci_irq(void)
{
    CPU_ITEM *cpu = &cpus->items[get_logic_cpu_id()];
    uint64_t count = __atomic_add_fetch(&cpu->irq_ahci_count, 1,
                                         __ATOMIC_RELAXED);
    bool sample = (count & 63U) == 1;
    uint64_t started = sample ? hpet_counter_now() : 0;
    int handled = 0;
    for (unsigned h = 0; h < ahci_hba_count; h++) {
        hba_mem_t *hba = ahci_hbas[h];
        uint32_t ports = hba->is;
        if (!ports) continue;
        for (int i = 0; i < ahci_mgr.count; i++) {
            ahci_device_t *dev = &ahci_mgr.dev[i];
            if (dev->hba != hba || !(ports & (1U << dev->port_no)))
                continue;
            uint32_t status = dev->port->is;
            if (status) {
                __atomic_fetch_or(&dev->pending_is, status, __ATOMIC_RELEASE);
                dev->port->is = status;
            }
        }
        hba->is = ports;
        for (int i = 0; i < ahci_mgr.count; i++) {
            ahci_device_t *dev = &ahci_mgr.dev[i];
            if (dev->hba != hba || !(ports & (1U << dev->port_no)) ||
                !spin_trylock(&dev->lock))
                continue;
            if (!dev->failed && !dev->recovering &&
                !((__atomic_load_n(&dev->pending_is, __ATOMIC_ACQUIRE) |
                   dev->port->is) & AHCI_PORT_FATAL_IS)) {
                ahci_collect_completed_locked(dev, dev->port->ci);
                ahci_refill_locked(dev);
                ahci_wake_completed_irq_locked(dev);
            }
            spin_unlock(&dev->lock);
        }
        handled = 1;
    }
    if (handled && ahci_mgr.event_ready)
        irq_event_signal_irq(&ahci_mgr.event);
    if (sample) {
        uint64_t delta = hpet_elapsed_ticks(started, hpet_counter_now());
        __atomic_fetch_add(&cpu->irq_ahci_sample_ticks, delta,
                           __ATOMIC_RELAXED);
        __atomic_fetch_add(&cpu->irq_ahci_samples, 1, __ATOMIC_RELAXED);
    }
    set_EOI();
}

static void ahci_finish_request(ahci_request_t *req, int status)
{
    list_head_t pending;
    INIT_LIST_HEAD(&pending);
    spin_lock(&req->wq.lock);
    req->status = status;
    req->finished = 1;
    list_splice_init(&req->wq.list, &pending);
    spin_unlock(&req->wq.lock);
    /* The caller may free req as soon as it observes finished. Only the
     * detached task nodes may be touched after releasing req->wq.lock. */
    while (!list_empty(&pending)) {
        list_head_t *first = pending.next;
        list_del_init(first);
        put_to_ready_list_first_io(container_of(first, pcb_t, wait_list_item));
    }
}

static void ahci_free_request(ahci_request_t *req)
{
    if (req->dma_pages)
        free_n_pages_4k(req->dma_pages, (uint64_t)easy_linear2phy(req->buffer));
    kfree(req);
}

/* A single waiter can be published from hard IRQ without blocking on either
 * its wait-queue lock or its CPU's ready-list lock. */
static bool ahci_finish_request_irq(ahci_request_t *req, int status)
{
    if (!spin_trylock(&req->wq.lock))
        return false;
    list_head_t *waiters = &req->wq.list;
    if (!list_empty(waiters) && waiters->next->next != waiters) {
        spin_unlock(&req->wq.lock);
        return false;
    }
    req->status = status;
    req->finished = 1;
    uint32_t wake_cpu = UINT32_MAX;
    if (!list_empty(waiters)) {
        pcb_t *task = container_of(waiters->next, pcb_t, wait_list_item);
        wake_cpu = task->cpuid;
        if (!try_put_to_ready_list_first_irq(task)) {
            req->finished = 0;
            spin_unlock(&req->wq.lock);
            return false;
        }
    }
    spin_unlock(&req->wq.lock);
    if (wake_cpu != UINT32_MAX)
        task_wakeup_notify(wake_cpu, true);
    return true;
}

/* -2 means DMA could still be active; callers must retain its buffers. */
static int ahci_stop_port_data(hba_port_t *port)
{
    port->cmd &= ~HBA_PxCMD_ST;
    int poll = 0;
    while ((port->cmd & HBA_PxCMD_CR) && poll++ < AHCI_RECOVERY_POLLS)
        hpet_udelay(AHCI_RECOVERY_POLL_US);
    if (port->cmd & HBA_PxCMD_CR)
        return -2;
    return 0;
}

static int ahci_restart_port(hba_port_t *port)
{
    int stopped = ahci_stop_port_data(port);
    if (stopped)
        return stopped;

    port->serr = UINT32_MAX;
    port->is = UINT32_MAX;
    /* ST=0 and CR=0 make DMA buffers safe to release, but outstanding CI
     * bits could execute again if ST is set. A port reset is needed first. */
    if (port->ci || port->sact)
        return -1;
    /* A busy device needs COMRESET, which is not yet supported here. */
    if (port->tfd & (ATA_DEV_BUSY | ATA_DEV_DRQ))
        return -1;
    if ((port->ssts & 0xf) != HBA_PORT_DET_PRESENT)
        return -1;
    port->cmd |= HBA_PxCMD_ST;
    return 0;
}

/* The caller has stopped command DMA, or owns the failed port permanently.
 * When CR remains set, active requests keep their private DMA buffers alive
 * after their waiting tasks receive an error. */
static void ahci_fail_outstanding_locked(ahci_device_t *dev, int status,
                                         bool dma_may_run)
{
    ahci_wake_completed_locked(dev);
    for (int s = 0; s < 32; s++) {
        ahci_request_t *req = dev->active[s];
        if (!req) continue;
        if (dma_may_run)
            req->retained_dma = 1;
        else
            dev->active[s] = NULL;
        if (!req->finished)
            ahci_finish_request(req, status);
    }
    while (!list_empty(&dev->req_queue)) {
        list_head_t *first = dev->req_queue.next;
        list_del_init(first);
        ahci_finish_request(container_of(first, ahci_request_t, list), status);
    }
}

static void ahci_register_device(hba_mem_t *hba, int port_no,
                                 uint32_t pci_address)
{
    if (ahci_mgr.count >= AHCI_MAX_DEVICES)
        return;
    ahci_device_t *d = &ahci_mgr.dev[ahci_mgr.count];
    memset(d, 0, sizeof(*d));
    d->hba = hba;
    d->port = &hba->ports[port_no];
    d->port_no = port_no;
    d->pci_address = pci_address;
    spin_lock_init(&d->lock);
    INIT_LIST_HEAD(&d->req_queue);
    INIT_LIST_HEAD(&d->completed);
    for (uint32_t i = 0; i < 32; i++)
    {
        d->active[i] = NULL;
    }

    if (init_command_fis_list(d)) {
        wb_printf("[ AHCI  ] port %d command engine initialization failed\n", port_no);
        ahci_discard_device(d);
        return;
    }
    hba->ports[port_no].serr = UINT32_MAX;
    hba->ports[port_no].is = UINT32_MAX;
    hba_prdt_entry_t identify_prdt[AHCI_PRDT_ENTRIES];
    uint16_t identify_prdtl;
    if (ahci_prepare_prdt(identify_prdt, &identify_prdtl, &d->identify, 1,
                          512, (uint64_t)vir_ptable4)) {
        ahci_discard_device(d);
        return;
    }
    if (ahci_send(d->port, 0, 1, &d->identify, COMMAND_IDENTIFY, 512, 0,
                  identify_prdt, identify_prdtl) || ahci_wait_identify(d->port)) {
        wb_printf("[ AHCI  ] port %d IDENTIFY failed\n", port_no);
        ahci_discard_device(d);
        return;
    }
    d->dma_supported = !!(d->identify.capabilities & (1U << 8));
    wb_printf("[ AHCI  ] port %d ATA %s data commands\n", port_no,
              d->dma_supported ? "DMA" : "PIO");
    if (ahci_register_block_device(d)) {
        ahci_discard_device(d);
        return;
    }
    ahci_mgr.count++;
    wb_printf("[ AHCI  ] registered device at port %d\n", port_no);
}

void *init_ahci_disk(int pcie_addr)
{
    hba_mem_t *hbamem = easy_phy2linear(read_pcie(MAKE_PCIE_ADDR_2(pcie_addr, BAR5)) & (~0xF));

    hbamem->ghc &= ~(1U << 1);
    for (int i = 0; i < 32; i++)
        if (hbamem->pi & (1U << i)) hbamem->ports[i].ie = 0;

    wb_printf("[ AHCI  ] detecting ahci:bar5 0x%x ver 0x%x\n", hbamem, hbamem->vs);
    for (int i = 0; i < 32; i++)
    {
        if (hbamem->pi & (1 << i))
        {
            int dt = check_type(&hbamem->ports[i]);
            if (dt == AHCI_DEV_SATA)
            {
                wb_printf("[ AHCI  ] SATA drive found at port %d\n", i);
                ahci_register_device(hbamem, i, pcie_addr);
            }
            else if (dt == AHCI_DEV_SATAPI)
                wb_printf("[ AHCI  ] SATAPI drive found at port %d\n", i);
            else if (dt == AHCI_DEV_SEMB)
                wb_printf("[ AHCI  ] SEMB drive found at port %d\n", i);
            else if (dt == AHCI_DEV_PM)
                wb_printf("[ AHCI  ] PM drive found at port %d\n", i);
        }
    }
    if (ahci_hba_count < sizeof(ahci_hbas) / sizeof(ahci_hbas[0])) {
        ahci_hbas[ahci_hba_count++] = hbamem;
        uint32_t target_cpu = irq_cpu_for_device(IRQ_DEVICE_AHCI);
        int irq = ahci_mgr.event_ready ?
                  pci_enable_msi(pcie_addr, ahci_irq, target_cpu) : -1;
        if (irq >= 0) {
            hbamem->is = UINT32_MAX;
            for (int i = 0; i < ahci_mgr.count; i++) {
                ahci_device_t *dev = &ahci_mgr.dev[i];
                if (dev->hba != hbamem) continue;
                dev->port->is = UINT32_MAX;
                dev->port->ie = AHCI_PORT_IRQS |
                                (dev->dma_supported ? 0 : AHCI_PORT_PIO_IRQ);
            }
            hbamem->ghc |= 1U << 1;
            wb_printf("[ AHCI  ] MSI vector %#x CPU %u, event-driven completion\n",
                      irq, target_cpu);
        } else {
            ahci_mgr.poll_fallback = 1;
            wb_printf("[ AHCI  ] MSI unavailable; polling fallback\n");
        }
    } else {
        ahci_mgr.poll_fallback = 1;
    }
    return (void *)0;
}

void ahci_kernel_thread(void) {
    uint64_t seen = irq_event_sequence(&ahci_mgr.event);
    while (1) {
        for (int i = 0; i < ahci_mgr.count; i++) {
            ahci_device_t *dev = &ahci_mgr.dev[i];
            void *retired_pages[3] = {0};

            spin_lock(&dev->lock);
            ahci_wake_completed_locked(dev);

            if (dev->recovering) {
                spin_unlock(&dev->lock);
                continue;
            }

            if (dev->failed) {
                /* A stop can finish after the bounded recovery poll. Keep
                 * request buffers pinned until both ST and CR are clear. */
                if (!(dev->port->cmd & (HBA_PxCMD_ST | HBA_PxCMD_CR))) {
                    for (int s = 0; s < 32; s++) {
                        ahci_request_t *req = dev->active[s];
                        if (!req) continue;
                        dev->active[s] = NULL;
                        if (!req->finished)
                            ahci_finish_request(req, OS_ERR_IO);
                    }
                    if (dev->command_pages[0]) {
                        /* The FIS receive engine may still write to page 0. */
                        dev->port->cmd &= ~HBA_PxCMD_FRE;
                        if (!(dev->port->cmd & (HBA_PxCMD_FRE | HBA_PxCMD_FR))) {
                            dev->port->clb = dev->port->clbu = 0;
                            dev->port->fb = dev->port->fbu = 0;
                            for (int p = 0; p < 3; p++) {
                                retired_pages[p] = dev->command_pages[p];
                                dev->command_pages[p] = NULL;
                            }
                        }
                    }
                }
                while (!list_empty(&dev->req_queue)) {
                    list_head_t *first = dev->req_queue.next;
                    list_del_init(first);
                    ahci_finish_request(container_of(first, ahci_request_t, list),
                                        OS_ERR_IO);
                }
                spin_unlock(&dev->lock);
                for (int p = 0; p < 3; p++) {
                    if (retired_pages[p])
                        kfree(retired_pages[p]);
                }
                continue;
            }

            uint32_t direct_status = dev->port->is;
            uint32_t port_status = direct_status |
                __atomic_exchange_n(&dev->pending_is, 0, __ATOMIC_ACQ_REL);
            uint32_t issued = dev->port->ci;
            if (port_status & AHCI_PORT_FATAL_IS) {
                uint32_t error_slot = (dev->port->cmd >> 8) & 31;
                dev->recovering = 1;
                spin_unlock(&dev->lock);
                wb_printf("[ AHCI  ] port %d error (is=%#x ci=%#x slot=%d)\n",
                          dev->port_no, port_status, issued, error_slot);

                /* Stop DMA before waking callers that own the transfer buffers. */
                int restarted = ahci_restart_port(dev->port);
                spin_lock(&dev->lock);
                dev->failed = restarted != 0;
                ahci_fail_outstanding_locked(dev, OS_ERR_IO,
                                             restarted == -2);
                __atomic_store_n(&dev->pending_is, 0, __ATOMIC_RELEASE);
                dev->recovering = 0;
                spin_unlock(&dev->lock);
                if (restarted)
                    wb_printf("[ AHCI  ] port %d recovery failed (is=%#x tfd=%#x)\n",
                              dev->port_no, port_status, dev->port->tfd);
                continue;
            }
            if (direct_status)
                dev->port->is = direct_status;

            ahci_collect_completed_locked(dev, issued);
            ahci_refill_locked(dev);
            ahci_wake_completed_locked(dev);
            spin_unlock(&dev->lock);
        }
        if (ahci_mgr.poll_fallback)
            sys_yield();
        else
            irq_event_wait(&ahci_mgr.event, &seen);
    }
}

/* Called with dev->lock held. PxCI can lag behind an active-slot update, so
 * both the software owner and the HBA issue bits must say the slot is free. */
static int ahci_available_slot(ahci_device_t *dev, bool flush)
{
    if (dev->failed || dev->recovering ||
        ((__atomic_load_n(&dev->pending_is, __ATOMIC_ACQUIRE) |
          dev->port->is) & AHCI_PORT_FATAL_IS))
        return -1;
    uint32_t issued = dev->port->ci | dev->port->sact;
    for (int s = 0; s < 32; s++) {
        if (dev->active[s]) {
            if (flush || dev->active[s]->flush)
                return -1;
        }
    }
    if (flush && issued)
        return -1;
    for (int s = 0; s < 32; s++)
        if (!dev->active[s] && !(issued & (1U << s)))
            return s;
    return -1;
}

static int ahci_issue_locked(ahci_device_t *dev, ahci_request_t *req, int slot)
{
    uint8_t command = req->flush ? COMMAND_FLUSH_CACHE_EXT :
        req->write ? (dev->dma_supported ? COMMAND_WRITE_DMA_LBA48 :
                                           COMMAND_WRITE_LBA48) :
                     (dev->dma_supported ? COMMAND_READ_DMA_LBA48 :
                                           COMMAND_READ_LBA48);
    req->slot = slot;
    dev->active[slot] = req;
    if (ahci_send(dev->port, req->lba, req->count, req->buffer, command,
                  req->flush ? 0 : dev->logical_sector_bytes, slot,
                  req->prdt, req->prdtl)) {
        dev->active[slot] = NULL;
        return -1;
    }
    __atomic_store_n(&req->issued_ns, hpet_time_ns(), __ATOMIC_RELEASE);
    return 0;
}

static void ahci_collect_completed_locked(ahci_device_t *dev, uint32_t issued)
{
    for (int s = 0; s < 32; s++) {
        ahci_request_t *req = dev->active[s];
        if (!req || (issued & (1U << s))) continue;
        dev->active[s] = NULL;
        req->status = 0;
        list_add_tail(&req->list, &dev->completed);
    }
}

static void ahci_refill_locked(ahci_device_t *dev)
{
    /* Queue order is also the flush barrier: a flush waits for every earlier
     * command, and later commands wait while the flush owns its slot. */
    while (!list_empty(&dev->req_queue)) {
        list_head_t *first = dev->req_queue.next;
        ahci_request_t *req = container_of(first, ahci_request_t, list);
        int slot = ahci_available_slot(dev, req->flush);
        if (slot < 0) break;
        list_del_init(first);
        bool is_flush = req->flush;
        if (ahci_issue_locked(dev, req, slot)) {
            req->status = OS_ERR_INVALID;
            list_add_tail(&req->list, &dev->completed);
        }
        if (is_flush) break;
    }
}

static void ahci_wake_completed_locked(ahci_device_t *dev)
{
    while (!list_empty(&dev->completed)) {
        list_head_t *first = dev->completed.next;
        list_del_init(first);
        ahci_request_t *req = container_of(first, ahci_request_t, list);
        ahci_finish_request(req, req->status);
    }
}

static void ahci_wake_completed_irq_locked(ahci_device_t *dev)
{
    list_head_t *pos = dev->completed.next;
    while (pos != &dev->completed) {
        list_head_t *next = pos->next;
        ahci_request_t *req = container_of(pos, ahci_request_t, list);
        int status = req->status;
        list_del_init(pos);
        /* A successful wake can let the caller free req immediately. */
        if (!ahci_finish_request_irq(req, status))
            list_add_tail(pos, &dev->completed);
        pos = next;
    }
}

/* Runs in the waiting task after an issued command's deadline. Quiesce the
 * whole port before releasing buffers; no command can enter during recovery. */
static void ahci_timeout_request(ahci_device_t *dev, ahci_request_t *req)
{
    uint8_t intr = io_cli();
    spin_lock(&dev->lock);
    if (!dev->recovering && !dev->failed &&
        !((__atomic_load_n(&dev->pending_is, __ATOMIC_ACQUIRE) |
           dev->port->is) & AHCI_PORT_FATAL_IS))
        ahci_collect_completed_locked(dev, dev->port->ci);
    ahci_wake_completed_locked(dev);
    if (req->finished) {
        if (!dev->recovering && !dev->failed)
            ahci_refill_locked(dev);
        spin_unlock(&dev->lock);
        io_set_intr(intr);
        return;
    }
    if (req->slot < 0) {
        /* The command is still queued, so its execution clock has not begun. */
        spin_unlock(&dev->lock);
        io_set_intr(intr);
        return;
    }
    if (dev->recovering || dev->failed) {
        /* Another task owns recovery, or the engine is already unsafe. Keep
         * this request's DMA pages until reboot rather than risk a late DMA. */
        req->retained_dma = 1;
        ahci_finish_request(req, OS_ERR_TIMEOUT);
        spin_unlock(&dev->lock);
        io_set_intr(intr);
        return;
    }
    dev->recovering = 1;
    if (dev->timeout_streak < AHCI_REQUEST_ATTEMPTS)
        dev->timeout_streak++;
    bool offline = dev->timeout_streak >= AHCI_REQUEST_ATTEMPTS;
    spin_unlock(&dev->lock);
    io_set_intr(intr);

    int restarted = offline ? ahci_stop_port_data(dev->port) :
                              ahci_restart_port(dev->port);
    intr = io_cli();
    spin_lock(&dev->lock);
    dev->failed = offline || restarted != 0;
    ahci_fail_outstanding_locked(dev, OS_ERR_TIMEOUT, restarted == -2);
    __atomic_store_n(&dev->pending_is, 0, __ATOMIC_RELEASE);
    dev->recovering = 0;
    spin_unlock(&dev->lock);
    io_set_intr(intr);
    wb_printf("[ AHCI  ] port %d command timeout; %s\n", dev->port_no,
              offline ? "port offline" :
              restarted == 0 ? "recovery succeeded" : "recovery failed");
}

static int ahci_submit_once(ahci_device_t *dev, uint64_t lba, uint32_t count,
                            void *buf, int write, int flush)
{
    uint64_t bytes = (uint64_t)count * dev->logical_sector_bytes;
    if ((!flush && (!count || !buf || !dev->logical_sector_bytes ||
                    bytes > AHCI_PRDT_BYTES)) ||
        (flush && (count || buf)))
        return OS_ERR_INVALID;
    ahci_request_t *req = kmalloc(sizeof(*req));
    if (!req) return OS_ERR_NO_MEMORY;
    memset(req, 0, sizeof(*req));

    req->lba = lba;
    req->count = count;
    req->write = write;
    req->flush = flush;
    req->slot = -1;
    req->finished = 0;
    init_wait_queue(&req->wq);
    INIT_LIST_HEAD(&req->list);
    if (!flush) {
        req->dma_pages = (bytes + 4095) / 4096;
        uint64_t dma_phy = alloc_n_pages_4k(req->dma_pages);
        if (!dma_phy) {
            kfree(req);
            return OS_ERR_NO_MEMORY;
        }
        req->buffer = easy_phy2linear(dma_phy);
        if (write)
            memcpy(req->buffer, buf, bytes);
        if (ahci_prepare_prdt(req->prdt, &req->prdtl, req->buffer, count,
                              dev->logical_sector_bytes,
                              (uint64_t)vir_ptable4)) {
            ahci_free_request(req);
            return OS_ERR_INVALID;
        }
    }

    /* The short issue path needs IRQ exclusion for its device lock. A fast
     * completion may run before this caller reaches its wait queue. */
    uint8_t intr = io_cli();
    spin_lock(&dev->lock);
    if (dev->failed || dev->recovering) {
        spin_unlock(&dev->lock);
        io_set_intr(intr);
        ahci_free_request(req);
        return OS_ERR_IO;
    }
    int slot = list_empty(&dev->req_queue) ?
               ahci_available_slot(dev, flush) : -1;
    bool queued = slot < 0;
    if (queued)
        list_add_tail(&req->list, &dev->req_queue);
    else if (ahci_issue_locked(dev, req, slot)) {
        spin_unlock(&dev->lock);
        io_set_intr(intr);
        ahci_free_request(req);
        return OS_ERR_INVALID;
    }
    spin_unlock(&dev->lock);
    io_set_intr(intr);
    if (queued && ahci_mgr.event_ready)
        irq_event_signal(&ahci_mgr.event);

    int status;
    for (;;) {
        /* Queued requests only wake periodically to recheck their issue time
         * and nudge the worker. The 15-second command deadline starts when
         * PxCI is written, regardless of how long the queue has waited. */
        uint64_t issued_ns = __atomic_load_n(&req->issued_ns, __ATOMIC_ACQUIRE);
        uint64_t deadline = issued_ns ? issued_ns + AHCI_REQUEST_TIMEOUT_NS :
                                        hpet_time_ns() + AHCI_QUEUE_RECHECK_NS;
        /* Completion and timed sleep share the wait lock, so an IRQ cannot
         * complete between the finished check and the scheduler handoff. */
        uint8_t wait_intr = io_cli();
        spin_lock(&req->wq.lock);
        if (req->finished) {
            status = req->status;
            spin_unlock(&req->wq.lock);
            io_set_intr(wait_intr);
            break;
        }
        wait_result_t result = wait_on_timeout_locked(&req->wq, deadline, false);
        io_set_intr(wait_intr);
        if (result == WAIT_TIMEOUT) {
            issued_ns = __atomic_load_n(&req->issued_ns, __ATOMIC_ACQUIRE);
            if (issued_ns && hpet_time_ns() >=
                             issued_ns + AHCI_REQUEST_TIMEOUT_NS)
                ahci_timeout_request(dev, req);
            else if (!issued_ns && ahci_mgr.event_ready)
                irq_event_signal(&ahci_mgr.event);
        }
    }

    if (!status && !flush && !write)
        memcpy(buf, req->buffer, bytes);
    if (!req->retained_dma)
        ahci_free_request(req);
    return status;
}

int ahci_submit(ahci_device_t *dev, uint64_t lba, uint32_t count,
                void *buf, int write, int flush)
{
    int result = OS_ERR_IO;
    for (int attempt = 0; attempt < AHCI_REQUEST_ATTEMPTS; attempt++) {
        result = ahci_submit_once(dev, lba, count, buf, write, flush);
        if (result == 0) {
            uint8_t intr = io_cli();
            spin_lock(&dev->lock);
            dev->timeout_streak = 0;
            spin_unlock(&dev->lock);
            io_set_intr(intr);
            break;
        }
        if (result != OS_ERR_IO && result != OS_ERR_TIMEOUT)
            break;
        if (dev->failed || dev->recovering)
            break;
    }
    return result;
}

// Check device type
static int check_type(hba_port_t *port)
{
    uint32_t ssts = port->ssts;
    uint8_t ipm = (ssts >> 8) & 0x0F;
    uint8_t det = ssts & 0x0F;

    if (det != HBA_PORT_DET_PRESENT) // Check drive status
        return AHCI_DEV_NULL;
    if (ipm != HBA_PORT_IPM_ACTIVE)
        return AHCI_DEV_NULL;

    switch (port->sig)
    {
    case SATA_SIG_ATAPI:
        return AHCI_DEV_SATAPI;
    case SATA_SIG_SEMB:
        return AHCI_DEV_SEMB;
    case SATA_SIG_PM:
        return AHCI_DEV_PM;
    default:
        return AHCI_DEV_SATA;
    }
}

static int ahci_wait_cmd_clear(hba_port_t *port, uint32_t mask)
{
    for (int poll = 0; poll < AHCI_RECOVERY_POLLS; poll++) {
        if (!(port->cmd & mask))
            return 0;
        hpet_udelay(AHCI_RECOVERY_POLL_US);
    }
    return (port->cmd & mask) ? -1 : 0;
}

static int ahci_wait_ready(hba_port_t *port)
{
    for (int poll = 0; poll < AHCI_IDENTIFY_POLLS; poll++) {
        if (!(port->tfd & (ATA_DEV_BUSY | ATA_DEV_DRQ)))
            return 0;
        hpet_udelay(AHCI_RECOVERY_POLL_US);
    }
    return (port->tfd & (ATA_DEV_BUSY | ATA_DEV_DRQ)) ? -1 : 0;
}

static int ahci_wait_identify(hba_port_t *port)
{
    for (int poll = 0; poll < AHCI_IDENTIFY_POLLS; poll++) {
        if (port->is & AHCI_PORT_FATAL_IS)
            return -1;
        if (!(port->ci & 1U))
            return (port->tfd & ATA_DEV_ERR) ? -1 : 0;
        hpet_udelay(AHCI_RECOVERY_POLL_US);
    }
    return -1;
}

static void ahci_discard_device(ahci_device_t *dev)
{
    if (dev->command_pages[0]) {
        if (stop_cmd(dev->port)) {
            /* The HBA may still DMA into these pages or identify. Keep this slot. */
            dev->failed = 1;
            ahci_mgr.count++;
            wb_printf("[ AHCI  ] port %d could not stop; DMA memory retained\n",
                      dev->port_no);
            return;
        }
        dev->port->clb = dev->port->clbu = 0;
        dev->port->fb = dev->port->fbu = 0;
        for (int i = 0; i < 3; i++) {
            if (dev->command_pages[i])
                kfree(dev->command_pages[i]);
        }
    }
    memset(dev, 0, sizeof(*dev));
}

static int init_command_fis_list(ahci_device_t *dev)
{
    /*
    内存消耗：cmd_list :32*32=1024---|->4k
            received_fis:256-------|
            cmd_table:32*256=8192(2个4k)
    */
    hba_port_t *port = dev->port;
    if (stop_cmd(port))
        return -1;
    char *addr = dev->command_pages[0] = kmalloc(4096);
    if (!addr)
        return -1;
    memset(addr, 0, 4096);
    // cmd_list
    hba_cmd_header_t *cmd_list = (void *)addr;
    port->clb = (uint32_t)(uint64_t)easy_linear2phy(addr);
    port->clbu = (uint32_t)((uint64_t)easy_linear2phy(addr) >> 32);
    // received_fis
    port->fb = (uint32_t)(uint64_t)(easy_linear2phy(addr) + 1024);
    port->fbu = (uint32_t)(((uint64_t)easy_linear2phy(addr) + 1024) >> 32);
    // cmd_table and prdt
    hba_cmd_tbl_t *cmd_table = dev->command_pages[1] = kmalloc(4096);
    if (!cmd_table)
        return -1;
    memset(cmd_table, 0, 4096);
    for (int i = 0; i < 16; i++)
    {
        cmd_list[i].ctba = (uint32_t)(uint64_t)easy_linear2phy(cmd_table + i);
        cmd_list[i].ctbau = (uint32_t)((uint64_t)easy_linear2phy(cmd_table + i) >> 32);
        cmd_list[i].prdtl = 8;
    }
    cmd_table = dev->command_pages[2] = kmalloc(4096);
    if (!cmd_table)
        return -1;
    memset(cmd_table, 0, 4096);
    for (int i = 0; i < 16; i++)
    {
        cmd_list[i + 16].ctba = (uint32_t)(uint64_t)easy_linear2phy(cmd_table + i);
        cmd_list[i + 16].ctbau = (uint32_t)((uint64_t)easy_linear2phy(cmd_table + i) >> 32);
        cmd_list[i + 16].prdtl = 8;
    }
    __asm__ __volatile__("mfence" ::: "memory");
    return start_cmd(port);
}

/* FRE must precede ST; ST requires CR=0 and a ready device. */
static int start_cmd(hba_port_t *port)
{
    if (ahci_wait_cmd_clear(port, HBA_PxCMD_CR))
        return -1;
    port->cmd |= HBA_PxCMD_FRE;
    if (ahci_wait_ready(port))
        return -1;
    if ((port->ssts & 0xf) != HBA_PORT_DET_PRESENT)
        return -1;
    port->cmd |= HBA_PxCMD_ST;
    return 0;
}

/* Stop command DMA before disabling FIS reception or moving its memory. */
static int stop_cmd(hba_port_t *port)
{
    port->cmd &= ~HBA_PxCMD_ST;
    if (ahci_wait_cmd_clear(port, HBA_PxCMD_CR))
        return -1;
    port->cmd &= ~HBA_PxCMD_FRE;
    return ahci_wait_cmd_clear(port, HBA_PxCMD_FR);
}

static int ahci_prepare_prdt(hba_prdt_entry_t *prdt, uint16_t *prdtl,
                             void *buf, uint32_t count, uint32_t sector_bytes,
                             uint64_t cr3)
{
    uint64_t remaining = (uint64_t)count * sector_bytes;
    uint64_t addr = (uint64_t)buf;
    if (!prdt || !prdtl || !buf || !count ||
        (sector_bytes != 512 && sector_bytes != 4096) ||
        remaining + (addr & 0xfff) > AHCI_PRDT_BYTES)
        return -1;
    memset(prdt, 0, AHCI_PRDT_ENTRIES * sizeof(*prdt));
    uint16_t entries = 0;
    while (remaining) {
        uint32_t bytes = 4096 - (addr & 0xfff);
        if (bytes > remaining)
            bytes = remaining;
        uint64_t phy = mem_linear2phy_get(addr, cr3);
        prdt[entries].dba = (uint32_t)phy;
        prdt[entries].dbau = (uint32_t)(phy >> 32);
        prdt[entries].dbc = bytes - 1;
        prdt[entries].i = 1;
        addr += bytes;
        remaining -= bytes;
        entries++;
    }
    *prdtl = entries;
    return 0;
}

int ahci_send(hba_port_t *port, uint64_t lba48, uint32_t count, void *buf,
              uint8_t command, uint32_t sector_bytes, int slot,
              const hba_prdt_entry_t *prdt, uint16_t prdtl)
{
    bool flush = command == COMMAND_FLUSH_CACHE_EXT;
    uint64_t remaining = (uint64_t)count * sector_bytes;
    uint64_t addr = (uint64_t)buf;
    if (slot < 0 || slot >= 32 ||
        (flush ? (count || buf || sector_bytes || prdtl) :
         (!count || !buf || !prdt || !prdtl ||
          prdtl > AHCI_PRDT_ENTRIES || (command == COMMAND_IDENTIFY ?
          sector_bytes != 512 :
          (sector_bytes != 512 && sector_bytes != 4096)) ||
          remaining + (addr & 0xfff) > AHCI_PRDT_BYTES)))
        return -1;
    hba_cmd_header_t *cmdheader = easy_phy2linear(port->clb | ((uint64_t)port->clbu << 32));
    cmdheader += slot;
    cmdheader->cfl = sizeof(fis_reg_h2d_t) / sizeof(uint32_t); // Command FIS size
    if (command == COMMAND_WRITE_LBA48 ||
        command == COMMAND_WRITE_DMA_LBA48)
        cmdheader->w = 1;
    else
        cmdheader->w = 0;
    hba_cmd_tbl_t *cmdtbl = easy_phy2linear(cmdheader->ctba | ((uint64_t)cmdheader->ctbau << 32));
    memset(cmdtbl, 0, sizeof(hba_cmd_tbl_t));
    if (prdtl)
        memcpy(cmdtbl->prdt_entry, prdt, prdtl * sizeof(*prdt));
    cmdheader->prdtl = prdtl;
    // Setup command
    fis_reg_h2d_t *cmdfis = (fis_reg_h2d_t *)(&cmdtbl->cfis);
    cmdfis->fis_type = FIS_TYPE_REG_H2D;
    cmdfis->c = 1; // Command
    cmdfis->command = command;
    cmdfis->lba0 = (uint8_t)lba48;
    cmdfis->lba1 = (uint8_t)(lba48 >> 8);
    cmdfis->lba2 = (uint8_t)(lba48 >> 16);
    cmdfis->device = 1 << 6; // LBA mode
    cmdfis->lba3 = (uint8_t)(lba48 >> 24);
    cmdfis->lba4 = (uint8_t)(lba48 >> 32);
    cmdfis->lba5 = (uint8_t)(lba48 >> 40);
    cmdfis->countl = count & 0xFF;
    cmdfis->counth = (count >> 8) & 0xFF;
    __asm__ __volatile__("mfence" ::: "memory");
    /* Only initial IDENTIFY needs the device-ready check. Ordinary commands
       may wait in PxCI while the HBA executes an earlier non-queued command. */
    if (command == COMMAND_IDENTIFY && ahci_wait_ready(port))
        return -1;
    /* PxCI is write-one-to-set: do not rewrite bits the HBA may clear. */
    port->ci = 1U << slot;
    __asm__ __volatile__("mfence" ::: "memory");
    return 0;
}

// Find a free command list slot
int find_cmdslot(hba_port_t *port)
{
    // If not set in SACT and CI, the slot is free
    uint32_t slots = (port->sact | port->ci);
    for (int i = 0; i < 32; i++)
    {
        if ((slots & 1) == 0)
            return i;
        slots >>= 1;
    }
    return -1;
}

uint64_t ahci_device_uid(ahci_identify_t *data)
{
    char serial[21] = {0};

    // 正确提取序列号（考虑字节序）
    for (int i = 0; i < 10; i++)
    {
        uint16_t word = ((uint16_t *)data->serial_number)[i];
        serial[i * 2] = (word >> 8) & 0xFF; // 高字节
        serial[i * 2 + 1] = word & 0xFF;    // 低字节
    }

    // 去除尾部空格
    int len = 20;
    while (len > 0 && serial[len - 1] == ' ')
    {
        len--;
    }

    // 生成UID（使用模型号增加熵值）
    uint64_t uid = 0xcbf29ce484222325UL;

    // 混合序列号
    for (int i = 0; i < len; i++)
    {
        uid ^= (uint64_t)serial[i];
        uid *= 0x100000001b3UL;
    }

    // 混合部分模型号增加唯一性
    for (int i = 0; i < 8; i++)
    {
        uid ^= (uint64_t)data->model_number[i];
        uid *= 0x100000001b3UL;
    }

    return uid;
}

void init_ahci_mem(void)
{
    memset(&ahci_mgr, 0, sizeof(ahci_mgr));
    ahci_hba_count = 0;
    if (irq_event_init(&ahci_mgr.event))
        ahci_mgr.poll_fallback = 1;
    else
        ahci_mgr.event_ready = 1;
}

static int ahci_block_transfer(block_device_t *bdev, uint64_t lba,
                               uint32_t count, void *buffer, int write)
{
    ahci_device_t *adev = (ahci_device_t *)bdev->private_data;
    uint32_t sector_bytes = bdev->block_size;
    if (sector_bytes != 512 && sector_bytes != 4096)
        return OS_ERR_UNSUPPORTED;
    if (count > bdev->total_blocks || lba > bdev->total_blocks - count)
        return OS_ERR_INVALID;
    if (count && !buffer)
        return OS_ERR_INVALID;

    /* AHCI PRD addresses and byte counts must be two-byte aligned. */
    uint8_t *bounce = NULL;
    if ((uint64_t)buffer & 1) {
        bounce = kmalloc(4096);
        if (!bounce)
            return OS_ERR_NO_MEMORY;
    }

    uint8_t *ptr = buffer;
    while (count) {
        uint32_t chunk = bounce ? 4096 / sector_bytes :
            (AHCI_PRDT_BYTES - ((uint64_t)ptr & 0xfff)) / sector_bytes;
        if (chunk > count)
            chunk = count;
        if (bounce && write)
            memcpy(bounce, ptr, chunk * sector_bytes);
        int result = ahci_submit(adev, lba, chunk, bounce ? bounce : ptr,
                                 write, 0);
        if (result < 0) {
            if (bounce)
                kfree(bounce);
            return result;
        }
        if (bounce && !write)
            memcpy(ptr, bounce, chunk * sector_bytes);
        ptr += chunk * sector_bytes;
        lba += chunk;
        count -= chunk;
    }
    if (bounce)
        kfree(bounce);
    return 0;
}

static int ahci_block_read(block_device_t *bdev,uint64_t lba,uint32_t count,void *buffer)
{
    return ahci_block_transfer(bdev, lba, count, buffer, 0);
}

static int ahci_block_write(block_device_t *bdev,uint64_t lba,uint32_t count,const void *buffer)
{
    return ahci_block_transfer(bdev, lba, count, (void *)buffer, 1);
}

static int ahci_block_flush(block_device_t *bdev)
{
    return ahci_submit(bdev->private_data, 0, 0, NULL, 0, 1);
}

static uint32_t ahci_identify_logical_sector_bytes(const ahci_identify_t *id)
{
    uint16_t info = id->sector_size_info;
    if ((info & 0xc000) != 0x4000 || !(info & (1u << 12)))
        return 512;
    return id->logical_sector_words == 2048 ? 4096 : 0;
}

static void ahci_identify_ascii(char *out, const uint8_t *raw,
                                unsigned length)
{
    /* ATA IDENTIFY stores each pair of ASCII bytes in reversed byte order. */
    for (unsigned i = 0; i < length; i += 2) {
        uint8_t first = raw[i + 1];
        uint8_t second = raw[i];
        out[i] = first >= 32 && first <= 126 ? first : '?';
        out[i + 1] = second >= 32 && second <= 126 ? second : '?';
    }
    while (length && out[length - 1] == ' ') length--;
    out[length] = 0;
}

static int ahci_register_block_device(ahci_device_t *adev)
{
    adev->logical_sector_bytes = ahci_identify_logical_sector_bytes(&adev->identify);
    if (!adev->logical_sector_bytes) {
        wb_printf("[ AHCI  ] port %d unsupported logical sector size\n",
                  adev->port_no);
        return -1;
    }
    block_device_t *bdev = kmalloc(sizeof(real_device_t));
    if (!bdev) {
        wb_printf("[ AHCI  ] failed to allocate block device\n");
        return -1;
    }
    memset(bdev, 0, sizeof(real_device_t));
    bdev->total_blocks = adev->identify.lba_sectors_48;
    bdev->block_size = adev->logical_sector_bytes;
    bdev->bus = BLOCK_BUS_AHCI;
    bdev->pci_address = adev->pci_address;
    bdev->controller_port = adev->port_no;
    ahci_identify_ascii(bdev->model, adev->identify.model_number, 40);
    ahci_identify_ascii(bdev->serial, adev->identify.serial_number, 20);
    ahci_identify_ascii(bdev->firmware,
                        adev->identify.firmware_revision, 8);
    unsigned speed = (adev->port->ssts >> 4) & 15;
    if (speed >= 1 && speed <= 3)
        bdev->link_kbps = 1500000U << (speed - 1);
    bdev->private_data = adev;
    bdev->type = BLOCK_DISK;
    bdev->removable_usb = 0;

    bdev->read  = ahci_block_read;
    bdev->write = ahci_block_write;
    bdev->flush = ahci_block_flush;

    if (block_register(bdev,false)) {
        wb_printf("[ AHCI  ] failed to register block device\n");
        kfree(bdev);
        return -1;
    }
    return 0;
}
