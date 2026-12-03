#include "machine/usb/uhci.h"
#include "machine/usb/config.h"
#include "machine/usb/bot.h"
#include "machine/usb/scan.h"
#include "machine/usb/timeout.h"
#include "machine/usb/hub.h"
#include "machine/pcie/pcie.h"
#include "machine/pcie/pcie_type0.h"
#include "mm/mm.h"
#include "lib/io.h"
#include "lib/string.h"
#include "lib/klog.h"
#include "const.h"
#include "task.h"
#include "lib/timer.h"
#include "fs/block.h"
#include "view/view.h"

extern uint64_t *vir_ptable4;

static list_head_t uhci_controllers = LIST_HEAD_INIT(uhci_controllers);

static int uhci_submit_control_request(struct uhci_controller *hc, uint8_t dev_addr,
                                       uint8_t max_packet, const uint8_t *setup,
                                       void *data, int len, int dir);
static int uhci_submit_scsi_command(struct usb_device *dev, uint8_t *cdb, int cdb_len,void *data, int data_len, int dir,uhci_request_t **tmp);
static int uhci_cache_command(void *context, const uint8_t *cdb,
                               uint8_t cdb_length, void *data,
                               uint16_t data_length, int data_in)
{
    return uhci_submit_scsi_command(context, (uint8_t *)cdb, cdb_length,
                                     data, data_length, data_in,
                                     NULL);
}
static int uhci_submit_rw_request(struct usb_device *dev, int write, uint64_t lba, uint32_t count, void *buffer);

#define UHCI_BOUNCE_PACKET_MAX 64
/* At full speed, 128 sectors need at most 1024 data TDs plus CBW/CSW. */
#define UHCI_RW_CHUNK_BYTES (128 * 512)
_Static_assert(sizeof(struct uhci_qh) <= 32 &&
               sizeof(struct uhci_td) <= 4096 - 32,
               "UHCI root schedule fits in one page");
_Static_assert(sizeof(uhci_request_t) <= 4096,
               "UHCI request and BOT status fit in one DMA32 page");

static uhci_request_t *uhci_alloc_request(void)
{
    uint64_t phy = alloc_n_pages_4k_dma32(1);
    return phy ? easy_phy2linear(phy) : NULL;
}

static void uhci_free_request(uhci_request_t *req)
{
    free_n_pages_4k(1, (uint64_t)easy_linear2phy(req));
}

typedef struct uhci_bounce {
    list_head_t list;
    uint64_t user_va;
    uint32_t length;
    uint8_t data[UHCI_BOUNCE_PACKET_MAX] __attribute__((aligned(64)));
} uhci_bounce_t;

/* Up to 32 crossing packets share one DMA32 page. */
_Static_assert(sizeof(uhci_bounce_t) == 128, "UHCI bounce packet layout");

static void uhci_copy_user_packet(uint64_t va, uint64_t cr3, void *data,
                                  uint32_t length, bool to_user)
{
    uint8_t *bytes = data;
    while (length) {
        uint64_t pa = mem_linear2phy_get(va, cr3);
        uint32_t part = 4096 - (pa & 0xfff);
        if (part > length) part = length;
        void *mapped = easy_phy2linear(pa);
        if (to_user) memcpy(mapped, bytes, part);
        else memcpy(bytes, mapped, part);
        va += part;
        bytes += part;
        length -= part;
    }
}

static bool uhci_data_uses_high_memory(uint64_t va, uint64_t cr3,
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

static void uhci_release_bounces(uhci_request_t *req, bool copy_back)
{
    while (!list_empty(&req->bounce_list)) {
        uhci_bounce_t *bounce = container_of(req->bounce_list.next,
                                             uhci_bounce_t, list);
        list_del_init(&bounce->list);
        if (copy_back && !req->bulk.write) {
            clflush_range(bounce->data, bounce->length);
            uhci_copy_user_packet(bounce->user_va, req->bulk.cr3,
                                  bounce->data, bounce->length, true);
        }
    }
    if (req->type == UHCI_REQ_BULK && req->bulk.bounce_phy) {
        free_n_pages_4k(1, req->bulk.bounce_phy);
        req->bulk.bounce_phy = 0;
    }
    if (req->type == UHCI_REQ_BULK && req->bulk.dma_phy) {
        void *dma = easy_phy2linear(req->bulk.dma_phy);
        if (copy_back && !req->bulk.write) {
            clflush_range(dma, req->bulk.data_expected_bytes);
            uhci_copy_user_packet((uint64_t)req->bulk.buffer, req->bulk.cr3,
                                  dma, req->bulk.data_expected_bytes, true);
        }
        free_n_pages_4k(req->bulk.dma_pages, req->bulk.dma_phy);
        req->bulk.dma_phy = 0;
    }
}

static int uhci_prepare_data_td(uhci_request_t *req, struct uhci_td *td,
                                uint64_t data_va, uint32_t chunk)
{
    uint64_t data_pa = mem_linear2phy_get(data_va, req->bulk.cr3);
    if ((data_pa & 0xfff) + chunk <= 4096 &&
        data_pa <= UINT32_MAX - (chunk - 1)) {
        td->buffer = (uint32_t)data_pa;
        clflush_range(easy_phy2linear(data_pa), chunk);
        return 0;
    }

    /* UHCI has one TD buffer pointer; keep crossing packets in one low page. */
    if (req->bulk.bounce_count == 4096 / sizeof(uhci_bounce_t)) return -1;
    if (!req->bulk.bounce_phy) {
        req->bulk.bounce_phy = alloc_n_pages_4k_dma32(1);
        if (!req->bulk.bounce_phy) return -1;
    }
    uint32_t offset = req->bulk.bounce_count++ * sizeof(uhci_bounce_t);
    uhci_bounce_t *bounce = (void *)((uint8_t *)easy_phy2linear(
                                    req->bulk.bounce_phy) + offset);
    bounce->user_va = data_va;
    bounce->length = chunk;
    if (req->bulk.write)
        uhci_copy_user_packet(data_va, req->bulk.cr3,
                              bounce->data, chunk, false);
    clflush_range(bounce->data, chunk);
    td->buffer = (uint32_t)(req->bulk.bounce_phy + offset +
                            ((uintptr_t)bounce->data - (uintptr_t)bounce));
    list_add_tail(&bounce->list, &req->bounce_list);
    return 0;
}

static int uhci_port_has_device(struct uhci_controller *hc, int port) {
    if (port < 0 || port >= hc->port_num)
        return -1;

    uint16_t portsc = io_inword(hc->io_base + UHCI_PORTSC1 + (port * 2));
    return (portsc & PORT_CCS) ? 1 : 0;
}

static struct uhci_controller *uhci_alloc_controller(uint8_t bus, uint8_t dev, uint8_t func) {
    struct uhci_controller *hc = kmalloc(sizeof(struct uhci_controller));
    if (!hc) return NULL;
    memset(hc, 0, sizeof(*hc));
    hc->bus = bus;
    hc->dev = dev;
    hc->func = func;
    hc->active_req = NULL;
    spin_lock_init(&hc->lock);
    INIT_LIST_HEAD(&hc->uhci_controller_list);
    INIT_LIST_HEAD(&hc->req_queue);
    atomic_set(&hc->next_tag,0);
    uintptr_t addr = MAKE_PCIE_ADDR(bus, dev, func, 0);
    uint32_t bar = read_pcie(MAKE_PCIE_ADDR(bus, dev, func, BAR4));
    if (!(bar & 1)) {
        kfree(hc);
        return NULL;
    }
    hc->io_base = (uint16_t)(bar & ~3);
    // 启用总线主控
    uint16_t cmd = read_pcie(MAKE_PCIE_ADDR_1(addr, 0, STATUS_COMMAND));
    cmd |= PCI_CMD_BUS_MASTER | PCI_CMD_IO_SPACE;
    write_pcie(MAKE_PCIE_ADDR_1(addr, 0, STATUS_COMMAND), cmd);
    return hc;
}

static int uhci_port_init(uint16_t io_base, int port)
{
    uint16_t v;

    v = uhci_port_read(io_base, port);
    if (!(v & PORT_CCS))
        return -1;

    uhci_port_write(io_base, port, v | PORT_PR);
    mdelay(50);

    v = uhci_port_read(io_base, port);
    uhci_port_write(io_base, port, v & ~PORT_PR);
    mdelay(10);

    v = uhci_port_read(io_base, port);
    uhci_port_write(io_base, port, v | PORT_PED);

    for (int attempt = 0; attempt < 20; attempt++) {
        v = uhci_port_read(io_base, port);
        if (!(v & PORT_CCS))
            return -1;
        if (v & PORT_PED)
            break;
        mdelay(1);
    }
    uhci_port_write(io_base, port, v | PORT_CSC | PORT_PEC);
    return (v & PORT_PED) ? 0 : -1;
}

#define UHCI_START_TIMEOUT_MS 100

static int uhci_wait_running(uint16_t io)
{
    for (int ms = 0; ms < UHCI_START_TIMEOUT_MS; ms++) {
        uint16_t status = io_inword(io + UHCI_USBSTS);
        if (status & (STS_HSE | STS_HCPE)) return -1;
        if (!(status & STS_HCHALTED)) return 0;
        mdelay(1);
    }
    return -1;
}

static int uhci_stop_after_failed_start(uint16_t io)
{
    uint16_t cmd = io_inword(io + UHCI_USBCMD);
    io_outword(io + UHCI_USBCMD, cmd & ~CMD_RUN);
    for (int ms = 0; ms < UHCI_START_TIMEOUT_MS; ms++) {
        if (io_inword(io + UHCI_USBSTS) & STS_HCHALTED) return 0;
        mdelay(1);
    }
    return -1;
}

static int uhci_hw_init(struct uhci_controller *hc) {
    uint16_t io = hc->io_base;
    int timeout;

    // 复位控制器
    io_outword(io + UHCI_USBCMD, CMD_HCRESET);
    
    // 等待复位完成
    timeout = 10;
    while ((io_inword(io + UHCI_USBCMD) & CMD_HCRESET) && timeout--) {
        mdelay(1);
    }
    if (timeout <= 0) {
        return -1;
    }
    
    // 分配帧列表
    uint64_t frame_phy = alloc_n_pages_4k_dma32(1);
    if (!frame_phy) return -1;
    hc->frame_list = easy_phy2linear(frame_phy);

    /* Keep both 16-byte-aligned schedule nodes in one DMA32 page. */
    uint64_t schedule_phy = alloc_n_pages_4k_dma32(1);
    hc->global_qh = schedule_phy ? easy_phy2linear(schedule_phy) : NULL;
    if (!hc->global_qh) {
        free_n_pages_4k(1, frame_phy);
        return -1;
    }
    hc->idle_td = (struct uhci_td *)((uint8_t *)hc->global_qh + 32);
    // 初始化空闲 TD（不活动）
    memset(hc->idle_td, 0, sizeof(struct uhci_td));
    hc->idle_td->link = UHCI_PTR_TERM;               // 终止
    clflush(hc->idle_td);
    // ctrl_status 为 0，Active 位为 0，不会执行传输
    // 初始化全局 QH
    memset(hc->global_qh, 0, sizeof(struct uhci_qh));
    hc->global_qh->horiz_link = UHCI_PTR_TERM;       // 水平链表终止
    clflush(hc->global_qh);
    hc->idle_td_phy = hc->global_qh->vert_link = (uint32_t)(schedule_phy + 32);
    // 将所有帧列表项指向 global_qh（带 Q 位）
    uint32_t qh_phys = (uint32_t)schedule_phy | UHCI_PTR_QH;
    for (int i = 0; i < UHCI_FRAMES; i++) {
        hc->frame_list->link[i] = qh_phys;
    }
    clflush_range(hc->frame_list,4096);
    // === 新增结束 ===

    // 设置帧列表基址
    io_outdword(io + UHCI_FLBASEADD, (uint32_t)frame_phy);

    io_outword(io + UHCI_USBCMD, CMD_MAX64 | CMD_CF | CMD_RUN);
    
    if (uhci_wait_running(io) != 0) {
        if (uhci_stop_after_failed_start(io) != 0)
            return -2; // 可能仍在 DMA，不能释放帧列表和 TD/QH
        free_n_pages_4k(1, schedule_phy);
        free_n_pages_4k(1, frame_phy);
        return -1;
    }

    // 初始化端口设备指针为 NULL
    hc->ports[0] = hc->ports[1] = NULL;
    hc->port_num = 2;

    return 0;
}

static void uhci_destroy_request(uhci_request_t *req) {
    if (req->type == UHCI_REQ_CONTROL && req->control.dma_phy) {
        if (req->status == 0 && req->control.dir && req->control.actual_length) {
            void *dma = easy_phy2linear(req->control.dma_phy);
            clflush_range((uint8_t *)dma + 8, req->control.actual_length);
            memcpy(req->control.data, (uint8_t *)dma + 8,
                   req->control.actual_length);
        }
        free_n_pages_4k(req->control.dma_pages, req->control.dma_phy);
    }
    if (req->type == UHCI_REQ_INTERRUPT_IN && req->interrupt.dma_phy) {
        if (req->status == 0 && req->interrupt.actual_length) {
            void *dma = easy_phy2linear(req->interrupt.dma_phy);
            clflush_range(dma, req->interrupt.actual_length);
            memcpy(req->interrupt.data, dma, req->interrupt.actual_length);
        }
        free_n_pages_4k(1, req->interrupt.dma_phy);
    }
    free_n_pages_4k(req->page_num,(uint64_t)easy_linear2phy(req->td_head));
}

/* Address zero is serialized by the topology worker. A failed SET_ADDRESS may
 * leave the device responding at its new address until that port is reset. */
static uint8_t *uhci_failed_address_slot(struct uhci_controller *hc,
                                         struct usb_device *parent, int port)
{
    return parent ? &parent->hub_failed_address[port - 1] :
                    &hc->root_failed_address[port];
}

static uint8_t uhci_reserve_address(struct uhci_controller *hc)
{
    spin_lock(&hc->lock);
    if (!hc->failed) {
        for (uint8_t address = 1; address <= 127; address++) {
            if (hc->address_used[address])
                continue;
            hc->address_used[address] = 1;
            hc->blocked_addresses[address] = 0;
            spin_unlock(&hc->lock);
            return address;
        }
    }
    spin_unlock(&hc->lock);
    return 0;
}

static void uhci_release_failed_address(struct uhci_controller *hc,
                                         uint8_t *slot)
{
    uint8_t address = *slot;
    if (!address)
        return;
    spin_lock(&hc->lock);
    hc->blocked_addresses[address] = 1;
    hc->address_used[address] = 0;
    spin_unlock(&hc->lock);
    *slot = 0;
}

static void uhci_release_retired_addresses(struct uhci_controller *hc,
                                            uint8_t bitmap[UHCI_ADDRESS_BITMAP_BYTES])
{
    spin_lock(&hc->lock);
    for (uint8_t address = 1; address <= 127; address++) {
        uint8_t mask = 1u << (address % 8);
        if (!(bitmap[address / 8] & mask))
            continue;
        hc->blocked_addresses[address] = 1;
        hc->address_used[address] = 0;
        bitmap[address / 8] &= ~mask;
    }
    spin_unlock(&hc->lock);
}

static void uhci_note_failed_address(struct usb_device *dev)
{
    uint8_t *slot = uhci_failed_address_slot(dev->hc, dev->parent, dev->port);
    if (*slot)
        wb_printf("[ UHCI  ] address %d retained; port already holds %d\n",
                  dev->address, *slot);
    else
        *slot = dev->address;
}

static int uhci_capacity_command_retry(struct usb_device *dev, uint8_t *cdb,
                                        uint8_t cdb_length, uint8_t *data,
                                        uint8_t data_length)
{
    for (int attempt = 0; attempt < 5; attempt++) {
        memset(data, 0, data_length);
        int ret = uhci_submit_scsi_command(dev, cdb, cdb_length,
                                            data, data_length, 1, NULL);
        if (ret == 0) return 0;
        if (ret != USB_BOT_COMMAND_FAILED) return -1;
        uint8_t sense_cdb[6] = {0x03, 0, 0, 0, 18, 0};
        uint8_t sense[18] = {0};
        if (uhci_submit_scsi_command(dev, sense_cdb, 6, sense,
                                      sizeof(sense), 1, NULL) != 0)
            return -1;
        wb_printf("[ UHCI  ] READ CAPACITY sense addr %d key=%#x asc=%#x ascq=%#x\n",
                  dev->address, sense[2] & 0x0f, sense[12], sense[13]);
        if (!usb_scsi_sense_retryable(sense) || attempt == 4)
            return -1;
        mdelay(100);
    }
    return -1;
}

static struct usb_device *uhci_enumerate_device(struct uhci_controller *hc,
                                                 struct usb_device *parent,
                                                 int port) {
    uint8_t setup[8];
    uint8_t buf[64]; // 临时缓冲区
    int ret;
    struct usb_device *dev = NULL;
    uint8_t dev_addr = 0; // 初始地址为0

    // 1. 确保端口已使能
    if (!parent) {
        if (uhci_port_init(hc->io_base, port) != 0)
            return NULL;
        uhci_release_failed_address(hc, &hc->root_failed_address[port]);
        uhci_release_retired_addresses(hc,
                                       hc->root_retired_addresses[port]);
    }
    klogf(KLOG_DEBUG, "uhci", "reading device descriptor on port %d", port);
    // 2. 获取设备描述符前8字节（得到最大包长）
    setup[0] = 0x80; // 方向 IN，设备到主机
    setup[1] = USB_REQ_GET_DESCRIPTOR;
    setup[2] = 0;                  // 高字节
    setup[3] = USB_DESC_DEVICE;    // 低字节
    setup[4] = 0;                  // 语言ID，0
    setup[5] = 0;
    setup[6] = 8;                  // 长度低字节
    setup[7] = 0;                  // 长度高字节

    memset(buf, 0, sizeof(buf));
    ret = uhci_submit_control_request(hc, dev_addr, 8, setup, buf, 8, 1); // dir=1 IN
    uint8_t max_packet_size;
    if (ret != 8 || usb_device_ep0_packet_size(buf, 8, 0,
                                               &max_packet_size) != 0) {
        return NULL;
    }

    // 3. 分配设备结构
    dev = kmalloc(sizeof(struct usb_device));
    if (!dev) return NULL;
    memset(dev, 0, sizeof(*dev));
    dev->hc = hc;
    dev->parent = parent;
    mutex_init(&dev->bot_lock);
    dev->port = port;
    dev->max_packet_size = max_packet_size;
    dev->speed = 0; // 全速（简化）
    // 4. 分配新地址
    dev->address = uhci_reserve_address(hc);
    if (!dev->address) {
        wb_printf("[ UHCI  ] no free address on hub %d port %d\n",
                  parent ? parent->address : 0, port);
        kfree(dev);
        return NULL;
    }
    wb_printf("[ UHCI  ] assigning address %d on hub %d port %d\n",
              dev->address, parent ? parent->address : 0, port);
    setup[0] = 0x00; // 方向 OUT，主机到设备
    setup[1] = USB_REQ_SET_ADDRESS;
    setup[2] = dev->address;
    setup[3] = 0;
    setup[4] = 0;
    setup[5] = 0;
    setup[6] = 0;
    setup[7] = 0;
    ret = uhci_submit_control_request(hc, dev_addr, max_packet_size,
                                      setup, NULL, 0, 0); // dir=0 OUT
    if (ret != 0) {
        wb_printf("[ UHCI  ] SET_ADDRESS %d failed: hub %d port %d ret=%d\n",
                  dev->address, parent ? parent->address : 0, port, ret);
        goto failed;
    }
    // 等待地址生效（USB规范要求至少2ms）
    mdelay(2);
    dev_addr = dev->address; // 后续使用新地址

    // 5. 获取完整设备描述符（18字节）
    setup[0] = 0x80;
    setup[1] = USB_REQ_GET_DESCRIPTOR;
    setup[2] = 0;
    setup[3] = USB_DESC_DEVICE;
    setup[4] = 0;
    setup[5] = 0;
    setup[6] = 18;
    setup[7] = 0;
    memset(buf, 0, sizeof(buf));
    ret = uhci_submit_control_request(hc, dev_addr, max_packet_size,
                                      setup, buf, 18, 1);
    if (ret != 18 || usb_device_descriptor_valid(buf, 18,
                                                max_packet_size) != 0) {
        wb_printf("[ UHCI  ] device descriptor failed: ret=%d class=%d\n",
                  ret, buf[4]);
        goto failed;
    }
    dev->vendor_id = (uint16_t)buf[8] | ((uint16_t)buf[9] << 8);
    dev->product_id = (uint16_t)buf[10] | ((uint16_t)buf[11] << 8);
    int is_hub = buf[4] == 9;
    if (is_hub && (buf[5] != 0 || buf[6] != 0)) {
        wb_printf("[ UHCI  ] unsupported hub subclass/protocol %d/%d\n",
                  buf[5], buf[6]);
        goto failed;
    }

    // 6. 获取配置描述符总长度
    setup[0] = 0x80;
    setup[1] = USB_REQ_GET_DESCRIPTOR;
    setup[2] = 0;
    setup[3] = USB_DESC_CONFIGURATION;
    setup[4] = 0;
    setup[5] = 0;
    setup[6] = 9;  // 完整配置描述符头
    setup[7] = 0;
    memset(buf, 0, sizeof(buf));
    ret = uhci_submit_control_request(hc, dev_addr, max_packet_size,
                                      setup, buf, 9, 1);
    uint16_t total_len;
    if (ret != 9 || usb_config_total_length(buf, 9, &total_len) != 0) {
        wb_printf("[ UHCI  ] config header failed: ret=%d\n", ret);
        goto failed;
    }

    // 7. 读取完整配置描述符
    uint8_t *conf_buf = kmalloc(total_len);
    if (!conf_buf) {
        goto failed;
    }
    memset(conf_buf, 0, total_len);
    setup[6] = total_len & 0xFF;
    setup[7] = total_len >> 8;
    ret = uhci_submit_control_request(hc, dev_addr, max_packet_size,
                                      setup, conf_buf, total_len, 1);
    if (ret != total_len) {
        wb_printf("[ UHCI  ] config read failed: ret=%d want=%d\n",
                  ret, total_len);
        kfree(conf_buf);
        goto failed;
    }

    // 8. 共用的有界解析器仅选择当前控制器可直接使用的 alt 0 BOT 接口。
    usb_bot_interface_t bot;
    usb_hub_interface_t hub_if;
    ret = is_hub ? usb_find_hub_interface(conf_buf, total_len, &hub_if) :
                   usb_find_bot_interface(conf_buf, total_len, &bot);
    kfree(conf_buf);
    if (ret != 0 || (!is_hub &&
        (bot.bulk_in_packet > UHCI_BOUNCE_PACKET_MAX ||
         bot.bulk_out_packet > UHCI_BOUNCE_PACKET_MAX))) {
        wb_printf("[ UHCI  ] config interface failed: class=%d ret=%d\n",
                  is_hub ? 9 : 8, ret);
        // 不是 U 盘，释放设备返回 NULL
        goto failed;
    }
    if (is_hub) {
        dev->is_hub = 1;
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
    }

    // 9. 设置配置
    setup[0] = 0x00;
    setup[1] = USB_REQ_SET_CONFIGURATION;
    setup[2] = is_hub ? hub_if.configuration : bot.configuration;
    setup[3] = 0;
    setup[4] = 0;
    setup[5] = 0;
    setup[6] = 0;
    setup[7] = 0;
    ret = uhci_submit_control_request(hc, dev_addr, max_packet_size,
                                      setup, NULL, 0, 0);
    if (ret != 0) {
        wb_printf("[ UHCI  ] SET_CONFIGURATION failed: address %d ret=%d\n",
                  dev->address, ret);
        goto failed;
    }

    if (is_hub) {
        uint8_t hub_data[7 + 2 * USB_HUB_BITMAP_BYTES] = {0};
        usb_hub_descriptor_t descriptor;
        uint16_t length = sizeof(hub_data);
        uint8_t hub_setup[8] = {
            0xa0, USB_HUB_REQ_GET_DESCRIPTOR, 0, USB_HUB_DESC_TYPE,
            0, 0, length & 0xff, length >> 8
        };
        ret = uhci_submit_control_request(hc, dev->address, max_packet_size,
                                          hub_setup, hub_data, length, 1);
        if (ret < 0 || usb_parse_hub_descriptor(hub_data, ret,
                                                &descriptor) != 0 ||
            hub_if.interrupt_packet <
                (descriptor.ports + 1 + 7) / 8 ||
            hub_if.interrupt_packet > UHCI_BOUNCE_PACKET_MAX) {
            wb_printf("[ UHCI  ] hub descriptor failed: ret=%d len=%d ports=%d ep=%d\n",
                      ret, hub_data[0], hub_data[2], hub_if.interrupt_packet);
            goto failed;
        }
        dev->hub_ports = descriptor.ports;
        dev->hub_power_good_2ms = descriptor.power_good_2ms;
        return dev;
    }

    // 10. 读取大小
    uint8_t cdb10[10] = {0x25};
    uint8_t capacity10[8];
    if (uhci_capacity_command_retry(dev, cdb10, sizeof(cdb10), capacity10,
                                     sizeof(capacity10)) != 0) {
        wb_printf("[ UHCI  ] READ CAPACITY(10) failed: address %d\n",
                  dev->address);
        goto failed;
    }
    if (capacity10[0] == 0xff && capacity10[1] == 0xff &&
        capacity10[2] == 0xff && capacity10[3] == 0xff) {
        uint8_t cdb16[16] = {0x9e, 0x10};
        uint8_t capacity16[32];
        cdb16[13] = sizeof(capacity16);
        if (uhci_capacity_command_retry(dev, cdb16, sizeof(cdb16),
                                         capacity16, sizeof(capacity16)) != 0 ||
            usb_scsi_capacity16(capacity16, &dev->block_count,
                                &dev->block_size) != 0 ||
            dev->block_count <= UINT32_MAX) {
            wb_printf("[ UHCI  ] READ CAPACITY(16) failed: address %d\n",
                      dev->address);
            goto failed;
        }
    } else {
        uint32_t blocks;
        if (usb_scsi_capacity10(capacity10, &blocks,
                                &dev->block_size) != 0) {
            wb_printf("[ UHCI  ] unsupported READ CAPACITY: address %d\n",
                      dev->address);
            goto failed;
        }
        dev->block_count = blocks;
    }
    if (dev->block_size != 512 && dev->block_size != 4096) {
        wb_printf("[ UHCI  ] unsupported logical block size %u: address %d\n",
                  dev->block_size, dev->address);
        goto failed;
    }
    dev->cache_policy = usb_scsi_probe_cache(uhci_cache_command, dev);
    return dev;

failed:
    uhci_note_failed_address(dev);
    kfree(dev);
    return NULL;
}

int init_uhci_controller(uint8_t bus, uint8_t dev, uint8_t func) {
    struct uhci_controller *hc = uhci_alloc_controller(bus, dev, func);
    if (!hc) return -1;

    int ret = uhci_hw_init(hc);
    if (ret != 0) {
        if (ret == -2) {
            wb_printf("[ UHCI  ] failed to stop controller; retaining DMA pages\n");
            return -1;
        }
        kfree(hc);
        return -1;
    }
    list_add_tail(&hc->uhci_controller_list,&uhci_controllers);
    return 0;
}

static int uhci_block_rw(struct block_device *dev, uint64_t lba,
                          uint32_t count, void *buffer, int write)
{
    if (!count) return 0;
    if (!buffer || lba >= dev->total_blocks ||
        count > dev->total_blocks - lba) return -1;
    struct usb_device *udev = dev->private_data;
    if (!udev || !udev->block_size ||
        udev->block_size > UHCI_RW_CHUNK_BYTES)
        return -1;
    uint32_t max_blocks = UHCI_RW_CHUNK_BYTES / udev->block_size;
    uint32_t done = 0;
    while (done < count) {
        uint32_t chunk = count - done > max_blocks ?
                         max_blocks : count - done;
        if (uhci_submit_rw_request(udev, write, lba + done, chunk,
                                   (uint8_t *)buffer +
                                   (size_t)done * udev->block_size) != 0)
            return -1;
        done += chunk;
    }
    return 0;
}

static int uhci_block_read(struct block_device* dev,uint64_t lba,uint32_t count,void* buffer){
    return uhci_block_rw(dev, lba, count, buffer, 0);
}

static int uhci_block_write(struct block_device* dev,uint64_t lba,uint32_t count,const void* buffer){
    return uhci_block_rw(dev, lba, count, (void *)buffer, 1);
}

static int uhci_block_flush(struct block_device *disk)
{
    struct usb_device *dev = disk->private_data;
    if (dev->cache_policy == USB_SCSI_CACHE_WRITE_THROUGH ||
        dev->cache_policy == USB_SCSI_CACHE_WCE_DISABLED) return 0;
    if (dev->cache_policy != USB_SCSI_CACHE_FLUSH10 &&
        dev->cache_policy != USB_SCSI_CACHE_FLUSH16) return -1;
    uint8_t cdb[16] = {0};
    uint8_t length = dev->cache_policy == USB_SCSI_CACHE_FLUSH16 ? 16 : 10;
    cdb[0] = length == 16 ? 0x91 : 0x35;
    return uhci_submit_scsi_command(dev, cdb, length,
                                    NULL, 0, 0, NULL) == 0 ? 0 : -1;
}

static int uhci_register_block_device(struct usb_device *udev)
{
    block_device_t *bdev = kmalloc(sizeof(real_device_t));
    if (!bdev) return -1;
    memset(bdev, 0, sizeof(real_device_t));
    bdev->total_blocks = udev->block_count;
    bdev->block_size = udev->block_size;
    bdev->bus = BLOCK_BUS_USB;
    bdev->pci_address = ((uint32_t)udev->hc->bus << 16) |
                        ((uint32_t)udev->hc->dev << 11) |
                        ((uint32_t)udev->hc->func << 8);
    struct usb_device *root = udev;
    while (root->parent) root = root->parent;
    bdev->controller_port = root->port + 1;
    bdev->vendor_id = udev->vendor_id;
    bdev->product_id = udev->product_id;
    bdev->usb_speed_kbps = udev->speed ? 1500 : 12000;
    bdev->private_data = udev;
    bdev->type = BLOCK_DISK;
    bdev->removable_usb = 1;

    bdev->read  = uhci_block_read;
    bdev->write = udev->cache_policy == USB_SCSI_CACHE_UNSAFE ?
                  NULL : uhci_block_write;
    bdev->flush = uhci_block_flush;
    wb_printf("[ UHCI  ] USB cache policy: %s\n",
              usb_scsi_cache_policy_name(udev->cache_policy));

    if (block_register(bdev,false)) {
        kfree(bdev);
        return -1;
    }
    udev->disk = bdev;
    return 0;
}

/* Called by one topology worker. A failed unpublish leaves this branch in
 * the tree so the worker can retry without reusing the old address. */
static int uhci_detach_device(struct usb_device *dev,
                              uint8_t retired[UHCI_ADDRESS_BITMAP_BYTES])
{
    if (!dev) return 0;
    if (dev->is_hub) {
        for (uint8_t i = 0; i < dev->hub_ports; i++) {
            struct usb_device *child = dev->children[i];
            if (!child) continue;
            if (uhci_detach_device(child, retired) != 0)
                return -1;
            dev->children[i] = NULL;
        }
        /* A previous partial child detach can leave addresses on this Hub's
         * port. Transfer them before the Hub object itself is destroyed. */
        for (uint8_t i = 0; i < dev->hub_ports; i++) {
            uint8_t failed = dev->hub_failed_address[i];
            if (failed)
                retired[failed / 8] |= 1u << (failed % 8);
            for (int byte = 0; byte < UHCI_ADDRESS_BITMAP_BYTES; byte++)
                retired[byte] |= dev->hub_retired_addresses[i][byte];
        }
    }

    block_device_t *disk = dev->disk;
    if (disk && block_disk_quiesce(disk) != 0)
        return -1;
    uhci_cancel_address(dev->hc, dev->address);
    if (disk) {
        while (block_disk_finish_offline(disk) != 0)
            sys_yield();
        /* No admitted block callback can dereference the old USB object. */
        disk->private_data = NULL;
        if (block_disk_unpublish(disk) != 0)
            return -1;
        dev->disk = NULL;
    }
    retired[dev->address / 8] |= 1u << (dev->address % 8);
    kfree(dev);
    return 0;
}

static int uhci_hub_feature(struct usb_device *hub, uint8_t port,
                            uint8_t request, uint16_t feature)
{
    uint8_t setup[8] = {
        0x23, request, feature & 0xff, feature >> 8,
        port, 0, 0, 0
    };
    return uhci_submit_control_request(hub->hc, hub->address,
                                       hub->max_packet_size, setup,
                                       NULL, 0, 0);
}

static int uhci_hub_port_status(struct usb_device *hub, uint8_t port,
                                uint16_t *status, uint16_t *change)
{
    uint8_t setup[8] = {0xa3, USB_HUB_REQ_GET_STATUS, 0, 0,
                        port, 0, 4, 0};
    uint8_t data[4] = {0};
    if (uhci_submit_control_request(hub->hc, hub->address,
                                    hub->max_packet_size, setup,
                                    data, 4, 1) != 4)
        return -1;
    *status = (uint16_t)data[0] | ((uint16_t)data[1] << 8);
    *change = (uint16_t)data[2] | ((uint16_t)data[3] << 8);
    return 0;
}

static int uhci_hub_local_status(struct usb_device *hub,
                                 uint16_t *status, uint16_t *change)
{
    uint8_t setup[8] = {0xa0, USB_HUB_REQ_GET_STATUS, 0, 0,
                        0, 0, 4, 0};
    uint8_t data[4] = {0};
    if (!status || !change ||
        uhci_submit_control_request(hub->hc, hub->address,
                                    hub->max_packet_size, setup,
                                    data, 4, 1) != 4)
        return -1;
    *status = (uint16_t)data[0] | ((uint16_t)data[1] << 8);
    *change = (uint16_t)data[2] | ((uint16_t)data[3] << 8);
    return 0;
}

static int uhci_hub_clear_local_change(struct usb_device *hub,
                                       uint16_t feature)
{
    uint8_t setup[8] = {0x20, USB_HUB_REQ_CLEAR_FEATURE,
                        feature & 0xff, feature >> 8, 0, 0, 0, 0};
    return uhci_submit_control_request(hub->hc, hub->address,
                                       hub->max_packet_size, setup,
                                       NULL, 0, 0);
}

static void uhci_attach_device(struct usb_device *dev, unsigned depth,
                               bool runtime);

static void uhci_scan_hub(struct usb_device *hub, unsigned depth,
                          bool runtime)
{
    if (depth >= 4) {
        wb_printf("[ UHCI  ] hub depth limit at address %d\n", hub->address);
        return;
    }
    for (uint8_t port = 1; port <= hub->hub_ports; port++) {
        if (uhci_hub_feature(hub, port, USB_HUB_REQ_SET_FEATURE,
                             USB_HUB_FEAT_PORT_POWER) != 0) {
            wb_printf("[ UHCI  ] hub %d port %d power failed\n",
                      hub->address, port);
            return;
        }
    }
    mdelay((uint32_t)hub->hub_power_good_2ms * 2 + 20);

    for (uint8_t port = 1; port <= hub->hub_ports; port++) {
        uint16_t status, change;
        if (uhci_hub_port_status(hub, port, &status, &change) != 0)
            continue;
        if (change & USB_HUB_PORT_CONNECTION) {
            if (uhci_hub_feature(hub, port, USB_HUB_REQ_CLEAR_FEATURE,
                                 USB_HUB_FEAT_C_CONNECTION) != 0)
                continue;
        }
        if (!(status & USB_HUB_PORT_CONNECTION)) {
            uhci_release_failed_address(hub->hc,
                                         &hub->hub_failed_address[port - 1]);
            uhci_release_retired_addresses(hub->hc,
                                            hub->hub_retired_addresses[port - 1]);
            continue;
        }

        hub->hub_retry_after[port - 1] =
            hpet_time_ns() + 1000000000ULL;
        if (!(status & USB_HUB_PORT_POWER) ||
            (status & USB_HUB_PORT_OVER_CURRENT))
            continue;

        mdelay(100); /* Debounce a port that was connected at startup. */
        if (uhci_hub_port_status(hub, port, &status, &change) != 0 ||
            !(status & USB_HUB_PORT_CONNECTION) ||
            !(status & USB_HUB_PORT_POWER) ||
            (status & USB_HUB_PORT_OVER_CURRENT))
            continue;
        if (uhci_hub_feature(hub, port, USB_HUB_REQ_SET_FEATURE,
                             USB_HUB_FEAT_PORT_RESET) != 0)
            continue;

        int ready = 0;
        for (int attempt = 0; attempt < 30; attempt++) {
            mdelay(10);
            if (uhci_hub_port_status(hub, port, &status, &change) != 0)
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
        if (uhci_hub_feature(hub, port, USB_HUB_REQ_CLEAR_FEATURE,
                             USB_HUB_FEAT_C_RESET) != 0 || !ready)
            continue;
        uhci_release_failed_address(hub->hc,
                                     &hub->hub_failed_address[port - 1]);
        uhci_release_retired_addresses(hub->hc,
                                        hub->hub_retired_addresses[port - 1]);
        if (change & USB_HUB_PORT_CONNECTION)
            uhci_hub_feature(hub, port, USB_HUB_REQ_CLEAR_FEATURE,
                             USB_HUB_FEAT_C_CONNECTION);
        if (change & USB_HUB_PORT_ENABLE)
            uhci_hub_feature(hub, port, USB_HUB_REQ_CLEAR_FEATURE,
                             USB_HUB_FEAT_C_ENABLE);
        if (status & USB_HUB_PORT_LOW_SPEED) {
            wb_printf("[ UHCI  ] hub %d port %d low-speed child skipped\n",
                      hub->address, port);
            continue;
        }

        struct usb_device *child = uhci_enumerate_device(hub->hc, hub, port);
        if (!child) {
            wb_printf("[ UHCI  ] hub %d port %d enumeration failed\n",
                      hub->address, port);
            continue;
        }
        hub->children[port - 1] = child;
        uhci_attach_device(child, depth + 1, runtime);
    }
}

static void uhci_attach_device(struct usb_device *dev, unsigned depth,
                               bool runtime)
{
    if (dev->is_mass_storage) {
        if (uhci_register_block_device(dev))
            wb_printf("[ UHCI  ] failed to register USB disk\n");
        else if (runtime)
            mbr_scan(dev->disk, false); /* new disks are not auto-mounted */
    } else if (dev->is_hub) {
        wb_printf("[ UHCI  ] hub address %d, ports %d\n",
                  dev->address, dev->hub_ports);
        uhci_scan_hub(dev, depth, runtime);
    }
}

static uint8_t uhci_request_address(const uhci_request_t *req)
{
    if (req->type == UHCI_REQ_CONTROL)
        return req->control.dev_addr;
    return req->dev ? req->dev->address : 0;
}

/* On success req->wq.lock stays held for sleep_on_locked. */
static int uhci_enqueue_request(struct uhci_controller *hc,
                                uhci_request_t *req)
{
    spin_lock(&hc->lock);
    uint8_t address = uhci_request_address(req);
    if (hc->failed || address > 127 || hc->blocked_addresses[address]) {
        spin_unlock(&hc->lock);
        return -1;
    }
    spin_lock(&req->wq.lock);
    list_add_tail(&req->list, &hc->req_queue);
    spin_unlock(&hc->lock);
    return 0;
}

void uhci_initial_scan(void) {
    struct uhci_controller *hc;
    wb_printf("[ UHCI ] initial scan: %d controllers\n",
              list_len(&uhci_controllers));
    list_for_each_entry(hc, &uhci_controllers, uhci_controller_list) {
        for (int port = 0; port < hc->port_num; port++) {
            if (uhci_port_has_device(hc, port)) {
                if (uhci_port_read(hc->io_base, port) & PORT_LS) {
                    wb_printf("[ UHCI  ] low-speed root port %d skipped\n", port);
                    continue;
                }
                wb_printf("[  UHCI ] found device on port %d\n",port);
                // 枚举该端口上的设备
                struct usb_device *dev = uhci_enumerate_device(hc, NULL, port);
                if (dev) {
                    hc->ports[port] = dev;
                    uhci_attach_device(dev, 0, false);
                }
            }
        }
    }
}

static void uhci_poll_root_ports(struct uhci_controller *hc, bool allow_attach)
{
    for (int port = 0; port < hc->port_num; port++) {
        uint16_t status = uhci_port_read(hc->io_base, port);
        if (!(status & PORT_CCS)) hc->root_parked[port] = 0;
        if (!(status & PORT_CCS))
            uhci_release_failed_address(hc,
                                         &hc->root_failed_address[port]);
        struct usb_device *old = hc->ports[port];
        if (old && ((status & PORT_CSC) || !(status & PORT_CCS))) {
            if (uhci_detach_device(old,
                                   hc->root_retired_addresses[port]) != 0)
                continue; /* Keep the change latched for a retry. */
            hc->ports[port] = NULL;
            hc->root_retry_after[port] =
                hpet_time_ns() + 1000000000ULL;
            wb_printf("[ UHCI  ] root port %d disconnected\n", port);
        }
        if (!(status & PORT_CCS))
            uhci_release_retired_addresses(hc,
                                            hc->root_retired_addresses[port]);
        if (status & (PORT_CSC | PORT_PEC))
            uhci_port_write(hc->io_base, port,
                            status | PORT_CSC | PORT_PEC);
        if (!allow_attach || hc->ports[port] || hc->root_parked[port] ||
            !(status & PORT_CCS) || (status & PORT_LS))
            continue;
        uint64_t now = hpet_time_ns();
        if (now < hc->root_retry_after[port])
            continue;
        mdelay(100); /* debounce before assigning address zero */
        status = uhci_port_read(hc->io_base, port);
        if (!(status & PORT_CCS))
            continue;
        struct usb_device *dev = uhci_enumerate_device(hc, NULL, port);
        if (!dev) {
            hc->root_retry_after[port] =
                hpet_time_ns() + 1000000000ULL;
            continue;
        }
        hc->ports[port] = dev;
        uhci_attach_device(dev, 0, true);
        wb_printf("[ UHCI  ] root port %d attached address %d\n",
                  port, dev->address);
    }
}

static void uhci_poll_hub(struct usb_device *hub, unsigned depth,
                          bool allow_attach)
{
    if (depth >= 4)
        return;
    uint64_t now = hpet_time_ns();
    if (hub->hub_status_uncertain && now < hub->hub_status_retry_after)
        return;
    bool fallback_due = hub->hub_status_polling &&
                        now >= hub->hub_status_poll_after;
    bool was_polling = hub->hub_status_polling;
    uint8_t bitmap[USB_HUB_BITMAP_BYTES] = {0};
    uint8_t length = (hub->hub_ports + 1 + 7) / 8;
    int changed = (hub->hub_status_uncertain ||
                   (was_polling && !fallback_due)) ? -2 :
                  uhci_hub_status_once(hub, bitmap, length);
    if (changed < 0 && changed != -2) {
        hub->hub_status_polling = 1;
        fallback_due = true;
        if (!was_polling)
            wb_printf("[ UHCI  ] hub %d status interrupt failed; polling ports\n",
                      hub->address);
    } else if (changed > 0) {
        hub->hub_status_polling = 0;
        if (was_polling)
            wb_printf("[ UHCI  ] hub %d status interrupt restored\n",
                      hub->address);
    }
    if (fallback_due)
        hub->hub_status_poll_after = now + 1000000000ULL;

    bool force_scan = allow_attach || fallback_due ||
                      (was_polling && changed > 0);
    if (hub->hub_status_uncertain ||
        force_scan || (changed > 0 && (bitmap[0] & 1u))) {
        uint16_t status = 0, change = 0;
        hub->hub_status_retry_after = now + 1000000000ULL;
        bool good = uhci_hub_local_status(hub, &status, &change) == 0 &&
                    !((status | change) &
                      ~(USB_HUB_STATUS_LOCAL_POWER |
                        USB_HUB_STATUS_OVER_CURRENT));
        if (good && (change & USB_HUB_STATUS_LOCAL_POWER))
            good = uhci_hub_clear_local_change(
                       hub, USB_HUB_FEAT_C_HUB_LOCAL_POWER) == 0;
        if (good && (change & USB_HUB_STATUS_OVER_CURRENT))
            good = uhci_hub_clear_local_change(
                       hub, USB_HUB_FEAT_C_HUB_OVER_CURRENT) == 0;
        good = good && !(status & (USB_HUB_STATUS_LOCAL_POWER |
                                  USB_HUB_STATUS_OVER_CURRENT));
        if (!good) hub->hub_status_uncertain = 1;
        if (hub->hub_status_uncertain) {
            bool detached = true;
            for (uint8_t port = 1; port <= hub->hub_ports; port++) {
                struct usb_device *child = hub->children[port - 1];
                if (!child) continue;
                if (uhci_detach_device(child,
                         hub->hub_retired_addresses[port - 1]) != 0) {
                    detached = false;
                    continue;
                }
                hub->children[port - 1] = NULL;
            }
            if (!good || !detached) return;
            hub->hub_status_uncertain = 0;
        }
        force_scan = true;
        wb_printf("[ UHCI  ] hub %d local status %#x change %#x\n",
                  hub->address, status, change);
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
        if (uhci_hub_port_status(hub, port, &status, &change) != 0) {
            hub->hub_retry_after[index] = now + 1000000000ULL;
            struct usb_device *old = hub->children[index];
            if (old && uhci_detach_device(old,
                         hub->hub_retired_addresses[index]) == 0)
                hub->children[index] = NULL;
            continue;
        }
        struct usb_device *old = hub->children[index];
        if (old && ((change & USB_HUB_PORT_CONNECTION) ||
                    !(status & USB_HUB_PORT_CONNECTION) ||
                    !(status & USB_HUB_PORT_ENABLE) ||
                    !(status & USB_HUB_PORT_POWER) ||
                    (status & USB_HUB_PORT_OVER_CURRENT))) {
            if (uhci_detach_device(old,
                                   hub->hub_retired_addresses[index]) != 0)
                continue; /* Leave C_CONNECTION set until detach succeeds. */
            hub->children[index] = NULL;
            wb_printf("[ UHCI  ] hub %d port %d disconnected\n",
                      hub->address, port);
        }
        if (change & USB_HUB_PORT_CONNECTION &&
            uhci_hub_feature(hub, port, USB_HUB_REQ_CLEAR_FEATURE,
                             USB_HUB_FEAT_C_CONNECTION) != 0)
            continue;
        if (change & USB_HUB_PORT_ENABLE &&
            uhci_hub_feature(hub, port, USB_HUB_REQ_CLEAR_FEATURE,
                             USB_HUB_FEAT_C_ENABLE) != 0)
            continue;
        if (change & USB_HUB_PORT_RESET &&
            uhci_hub_feature(hub, port, USB_HUB_REQ_CLEAR_FEATURE,
                             USB_HUB_FEAT_C_RESET) != 0)
            continue;
        if (change & USB_HUB_PORT_OVER_CURRENT &&
            uhci_hub_feature(hub, port, USB_HUB_REQ_CLEAR_FEATURE,
                             USB_HUB_FEAT_C_OVER_CURRENT) != 0)
            continue;
        if (!(status & USB_HUB_PORT_CONNECTION)) {
            hub->hub_parked[index] = 0;
            uhci_release_failed_address(hub->hc,
                                         &hub->hub_failed_address[index]);
            uhci_release_retired_addresses(hub->hc,
                                            hub->hub_retired_addresses[index]);
            hub->hub_retry_after[index] = 0;
            continue;
        }
        if (!(status & USB_HUB_PORT_POWER) ||
            (status & USB_HUB_PORT_OVER_CURRENT)) {
            hub->hub_retry_after[index] = now + 1000000000ULL;
            continue;
        }
        if (hub->children[index]) {
            hub->hub_retry_after[index] = 0;
            continue;
        }
        if (hub->hub_parked[index]) {
            hub->hub_retry_after[index] = now + 1000000000ULL;
            continue;
        }
        if (!allow_attach) {
            hub->hub_retry_after[index] = 0;
            continue;
        }
        if (status & USB_HUB_PORT_LOW_SPEED) {
            wb_printf("[ UHCI  ] hub %d port %d low-speed child skipped\n",
                      hub->address, port);
            hub->hub_retry_after[index] = 0;
            continue;
        }

        /* After clearing C_CONNECTION, keep retrying failed enumeration. */
        hub->hub_retry_after[index] = now + 1000000000ULL;
        mdelay(100);
        if (uhci_hub_port_status(hub, port, &status, &change) != 0 ||
            !(status & USB_HUB_PORT_CONNECTION) ||
            !(status & USB_HUB_PORT_POWER) ||
            (status & USB_HUB_PORT_OVER_CURRENT) ||
            uhci_hub_feature(hub, port, USB_HUB_REQ_SET_FEATURE,
                             USB_HUB_FEAT_PORT_RESET) != 0)
            continue;

        bool ready = false;
        for (int attempt = 0; attempt < 30; attempt++) {
            mdelay(10);
            if (uhci_hub_port_status(hub, port, &status, &change) != 0)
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
        if (change & USB_HUB_PORT_RESET &&
            uhci_hub_feature(hub, port, USB_HUB_REQ_CLEAR_FEATURE,
                             USB_HUB_FEAT_C_RESET) != 0)
            ready = false;
        if (change & USB_HUB_PORT_ENABLE &&
            uhci_hub_feature(hub, port, USB_HUB_REQ_CLEAR_FEATURE,
                             USB_HUB_FEAT_C_ENABLE) != 0)
            ready = false;
        if (!ready)
            continue;
        uhci_release_failed_address(hub->hc,
                                     &hub->hub_failed_address[index]);
        uhci_release_retired_addresses(hub->hc,
                                        hub->hub_retired_addresses[index]);

        struct usb_device *child = uhci_enumerate_device(hub->hc, hub, port);
        if (!child)
            continue;
        hub->children[index] = child;
        hub->hub_retry_after[index] = 0;
        uhci_attach_device(child, depth + 1, true);
        wb_printf("[ UHCI  ] hub %d port %d attached address %d\n",
                  hub->address, port, child->address);
    }

    for (uint8_t port = 0; port < hub->hub_ports; port++) {
        struct usb_device *child = hub->children[port];
        if (child && child->is_hub)
            uhci_poll_hub(child, depth + 1, allow_attach);
    }
}

static void uhci_quiesce_tree(struct usb_device *dev)
{
    if (!dev) return;
    for (uint8_t port = 0; port < dev->hub_ports; port++)
        uhci_quiesce_tree(dev->children[port]);
    if (dev->disk) block_disk_quiesce(dev->disk);
}

/* A failed HC may still own TD pages. Keep the topology objects and DMA until
 * HCHalted and request retirement have both been observed by the worker. */
static bool uhci_retire_failed_controller(struct uhci_controller *hc)
{
    spin_lock(&hc->lock);
    bool failed = hc->failed;
    bool safe = failed && !hc->active_req && !hc->retiring_req &&
                list_empty(&hc->req_queue) &&
                (io_inword(hc->io_base + UHCI_USBSTS) & STS_HCHALTED);
    spin_unlock(&hc->lock);
    if (!failed) return false;

    for (int port = 0; port < hc->port_num; port++)
        uhci_quiesce_tree(hc->ports[port]);
    if (!safe) return true;

    for (int port = 0; port < hc->port_num; port++) {
        struct usb_device *dev = hc->ports[port];
        if (!dev) continue;
        if (uhci_detach_device(dev, hc->root_retired_addresses[port]) != 0)
            continue;
        hc->ports[port] = NULL;
        wb_printf("[ UHCI  ] failed controller root port %d offline\n", port);
    }
    return true;
}

/* Only the topology thread traverses and replaces these device links. */
static enum usb_unplug_result uhci_unplug_device(
    struct usb_device **link, uint8_t retired[UHCI_ADDRESS_BITMAP_BYTES],
    uint8_t *parked, uint64_t disk_id)
{
    struct usb_device *dev = *link;
    if (!dev) return USB_UNPLUG_NOT_FOUND;
    if (dev->disk && dev->disk->id == disk_id) {
        block_device_t *disk = dev->disk;
        struct uhci_controller *hc = dev->hc;
        if (hc->failed) return USB_UNPLUG_FAILED;
        block_get(disk); /* Unpublish may release the registering owner. */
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
        int detached = uhci_detach_device(dev, retired);
        if (detached == 0) *link = NULL;
        enum usb_unplug_result result = detached == 0 &&
            (!hc->failed ||
             (io_inword(hc->io_base + UHCI_USBSTS) & STS_HCHALTED)) ?
            USB_UNPLUG_SAFE : USB_UNPLUG_FAILED;
        block_put(disk);
        return result;
    }
    for (uint8_t port = 0; port < dev->hub_ports; port++) {
        enum usb_unplug_result result = uhci_unplug_device(
            &dev->children[port], dev->hub_retired_addresses[port],
            &dev->hub_parked[port], disk_id);
        if (result != USB_UNPLUG_NOT_FOUND) return result;
    }
    return USB_UNPLUG_NOT_FOUND;
}

static enum usb_unplug_result uhci_manual_unplug(uint64_t disk_id)
{
    struct uhci_controller *hc;
    list_for_each_entry(hc, &uhci_controllers, uhci_controller_list)
        for (int port = 0; port < hc->port_num; port++) {
            enum usb_unplug_result result = uhci_unplug_device(
                &hc->ports[port], hc->root_retired_addresses[port],
                &hc->root_parked[port], disk_id);
            if (result != USB_UNPLUG_NOT_FOUND) return result;
        }
    return USB_UNPLUG_NOT_FOUND;
}

void uhci_topology_thread(void)
{
    uint64_t scanned = 0;
    uint64_t unplug_seen = 0;
    while (1) {
        uint64_t unplug = usb_unplug_generation();
        if (unplug != unplug_seen) {
            enum usb_unplug_result result =
                uhci_manual_unplug(usb_unplug_disk_id());
            usb_unplug_finished(USB_SCAN_UHCI, unplug, result);
            unplug_seen = unplug;
        }
        uint64_t requested = usb_scan_generation(USB_SCAN_UHCI);
        bool allow_attach = requested != scanned;
        struct uhci_controller *hc;
        list_for_each_entry(hc, &uhci_controllers, uhci_controller_list) {
            if (uhci_retire_failed_controller(hc)) continue;
            uhci_poll_root_ports(hc, allow_attach);
            for (int port = 0; port < hc->port_num; port++) {
                struct usb_device *dev = hc->ports[port];
                if (dev && dev->is_hub)
                    uhci_poll_hub(dev, 0, allow_attach);
            }
        }
        if (allow_attach) {
            scanned = requested;
            usb_scan_finished(USB_SCAN_UHCI, scanned);
        }
        (void)sys_sleep_ms(allow_attach ? 10 : 250);
    }
}

static int uhci_submit_control_request(struct uhci_controller *hc, uint8_t dev_addr,
                                       uint8_t max_packet, const uint8_t *setup,
                                       void *data, int len, int dir) {
    if (!setup || len < 0 || len > USB_CONFIG_MAX_LENGTH ||
        (len && !data) ||
        (max_packet != 8 && max_packet != 16 &&
         max_packet != 32 && max_packet != 64))
        return -1;
    uhci_request_t *req = uhci_alloc_request();
    if (!req) return -1;

    memset(req, 0, sizeof(uhci_request_t));
    req->type = UHCI_REQ_CONTROL;
    req->control.dev_addr = dev_addr;
    memcpy(req->control.setup, setup, 8);
    req->control.data = data;
    req->control.data_len = len;
    req->control.dir = dir;
    req->control.max_packet = max_packet;
    req->finished = 0;
    req->dev = NULL;
    init_wait_queue(&req->wq);

    if (uhci_enqueue_request(hc, req) != 0) {
        uhci_free_request(req);
        return -1;
    }

    sleep_on_locked(&req->wq);

    /* Control callers receive the actual data length, or a negative error. */
    int status = req->status < 0 ? req->status :
                 (int)req->control.actual_length;
    uhci_free_request(req);
    return status;
}

int uhci_hub_status_once(usb_device_t *hub, uint8_t *buffer, uint8_t length)
{
    if (!hub || !hub->is_hub || !hub->hc || !buffer || !length ||
        length > hub->hub_interrupt_packet ||
        length > UHCI_BOUNCE_PACKET_MAX)
        return -1;
    uhci_request_t *req = uhci_alloc_request();
    if (!req) return -1;
    memset(req, 0, sizeof(*req));
    req->type = UHCI_REQ_INTERRUPT_IN;
    req->dev = hub;
    req->interrupt.data = buffer;
    req->interrupt.length = length;
    req->interrupt.toggle = hub->hub_interrupt_toggle;
    init_wait_queue(&req->wq);

    struct uhci_controller *hc = hub->hc;
    if (uhci_enqueue_request(hc, req) != 0) {
        uhci_free_request(req);
        return -1;
    }
    sleep_on_locked(&req->wq);

    int status = req->status == 0 ? req->interrupt.actual_length : req->status;
    if (status >= 0)
        hub->hub_interrupt_toggle ^= 1;
    uhci_free_request(req);
    return status;
}

static int uhci_bot_control(void *context, const uint8_t setup[8])
{
    struct usb_device *dev = context;
    return uhci_submit_control_request(dev->hc, dev->address,
                                       dev->max_packet_size, setup, NULL, 0, 0);
}

/* A short IN can end DATA early, but a valid CSW cannot claim that the
 * device processed more bytes than the host actually received. */
static bool uhci_short_csw_consistent(const uhci_request_t *req)
{
    if (!req->bulk.short_seen) return true;
    uint32_t residue = (uint32_t)req->bulk.csw[8] |
                       ((uint32_t)req->bulk.csw[9] << 8) |
                       ((uint32_t)req->bulk.csw[10] << 16) |
                       ((uint32_t)req->bulk.csw[11] << 24);
    return residue <= req->bulk.data_expected_bytes &&
           req->bulk.data_expected_bytes - residue <=
               req->bulk.short_data_bytes;
}

/* Caller holds dev->bot_lock until recovery and request cleanup finish. */
static int uhci_bot_complete(struct usb_device *dev, uhci_request_t *req,
                             usb_bot_control_fn control, void *context)
{
    int transport_status = req->status;
    int result = transport_status;
    if (result == 0)
        result = usb_bot_check_csw(req->bulk.cbw, req->bulk.csw,
                                   req->bulk.csw_actual_length);
    if (transport_status == 0 && result != USB_BOT_RESET_REQUIRED &&
        !uhci_short_csw_consistent(req))
        result = USB_BOT_RESET_REQUIRED;
    if (transport_status == 0) {
        dev->bulk_in_toggle = req->bulk.next_in_toggle;
        dev->bulk_out_toggle = req->bulk.next_out_toggle;
    }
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

static int uhci_submit_rw_request(struct usb_device *dev, int write, uint64_t lba, uint32_t count, void *buffer) {
    if (count == 0) return 0;
    if (!buffer || !dev->block_size ||
        count > UHCI_RW_CHUNK_BYTES / dev->block_size ||
        lba >= dev->block_count ||
        count > dev->block_count - lba) return -1;
    mutex_lock(&dev->bot_lock);
    if (dev->bot_reset_required) {
        mutex_unlock(&dev->bot_lock);
        return -1;
    }
    struct uhci_controller *hc = dev->hc;
    uhci_request_t *req = uhci_alloc_request();
    if (!req) {
        mutex_unlock(&dev->bot_lock);
        return -1;
    }

    memset(req, 0, sizeof(uhci_request_t));
    req->type = UHCI_REQ_BULK;
    req->dev = dev;
    req->bulk.write = write;
    req->bulk.lba = lba;
    req->bulk.count = count;
    req->bulk.buffer = buffer;
    req->bulk.cr3 = get_current()->cr3;          // 保存当前进程的页表基址
    req->bulk.data_len = 0;
    req->finished = 0;

    init_wait_queue(&req->wq);

    uint8_t cdb[16], cdb_length;
    if (usb_scsi_rw_cdb(cdb, &cdb_length, lba, count, write) != 0) {
        uhci_free_request(req);
        mutex_unlock(&dev->bot_lock);
        return -1;
    }
    uint32_t tag = atomic_inc_return(&hc->next_tag);
    usb_bot_make_cbw(req->bulk.cbw, tag, count * dev->block_size, 0, !write,
                     cdb, cdb_length);

    // ----- 将请求加入控制器队列并等待完成 -----
    if (uhci_enqueue_request(hc, req) != 0) {
        uhci_free_request(req);
        mutex_unlock(&dev->bot_lock);
        return -1;
    }

    sleep_on_locked(&req->wq);      // 等待请求完成

    int status = uhci_bot_complete(dev, req, uhci_bot_control, dev);
    uhci_free_request(req);
    mutex_unlock(&dev->bot_lock);
    return status;
}

static int uhci_submit_scsi_command(struct usb_device *dev, uint8_t *cdb, int cdb_len,void *data, int data_len, int dir,uhci_request_t **tmp)  // dir: 1=IN, 0=OUT
{
    if (!cdb || cdb_len < 1 || cdb_len > 16 || data_len < 0 ||
        (data_len && !data)) return USB_BOT_TRANSPORT_FAILED;
    mutex_lock(&dev->bot_lock);
    if (dev->bot_reset_required) {
        mutex_unlock(&dev->bot_lock);
        return USB_BOT_TRANSPORT_FAILED;
    }
    struct uhci_controller *hc = dev->hc;
    uhci_request_t *req = uhci_alloc_request();
    if (!req) {
        mutex_unlock(&dev->bot_lock);
        return USB_BOT_TRANSPORT_FAILED;
    }

    memset(req, 0, sizeof(uhci_request_t));
    req->type = UHCI_REQ_BULK;           // 仍使用批量传输类型
    req->dev = dev;
    req->bulk.write = (dir == 0);        // 若dir=0，表示主机发送数据（写设备）；对于SCSI命令，数据方向由命令决定
    req->bulk.buffer = data;              // 数据缓冲区（可能为NULL）
    req->bulk.count = 0;                   // 不使用LBA和块数，这里保留但不用
    req->bulk.data_len = (uint32_t)data_len;
    req->bulk.cr3 = get_current()->cr3;    // 用于地址转换
    req->finished = 0;
    init_wait_queue(&req->wq);

    // 构造CBW
    uint32_t tag = atomic_inc_return(&hc->next_tag);

    usb_bot_make_cbw(req->bulk.cbw, tag, data_len, 0, dir, cdb, cdb_len);

    // CSW 清零
    memset(req->bulk.csw, 0, 13);

    // 将请求加入队列
    if (uhci_enqueue_request(hc, req) != 0) {
        uhci_free_request(req);
        mutex_unlock(&dev->bot_lock);
        return USB_BOT_TRANSPORT_FAILED;
    }

    sleep_on_locked(&req->wq);   // 等待完成

    int status = uhci_bot_complete(dev, req, uhci_bot_control, dev);
    if (tmp)
        *tmp = req;
    else
        uhci_free_request(req);
    mutex_unlock(&dev->bot_lock);
    return status;
}

static int uhci_build_control_request(uhci_request_t *req) {
    if (req->control.data_len < 0 ||
        req->control.data_len > USB_CONFIG_MAX_LENGTH ||
        !req->control.max_packet ||
        (req->control.data_len && !req->control.data))
        return -1;
    uint32_t len = req->control.data_len;
    uint32_t packet = req->control.max_packet;
    uint32_t data_tds = (len + packet - 1) / packet;
    uint32_t td_count = data_tds + 2;
    uint8_t address = req->control.dev_addr;

    req->page_num = (td_count + NUM_OF_TD_IN_4K_PAGE - 1) /
                    NUM_OF_TD_IN_4K_PAGE;
    uint64_t td_phy = alloc_n_pages_4k_dma32(req->page_num);
    if (!td_phy) return -1;
    req->control.dma_pages = (len + 8 + 4095) / 4096;
    req->control.dma_phy = alloc_n_pages_4k_dma32(req->control.dma_pages);
    if (!req->control.dma_phy) {
        free_n_pages_4k(req->page_num, td_phy);
        return -1;
    }
    struct uhci_td *tds = easy_phy2linear(td_phy);
    uint8_t *dma = easy_phy2linear(req->control.dma_phy);
    memset(tds, 0, req->page_num << 12);
    memcpy(dma, req->control.setup, 8);
    if (len && !req->control.dir)
        memcpy(dma + 8, req->control.data, len);

    for (uint32_t i = 0; i < td_count; i++) {
        struct uhci_td *td = (void *)((uintptr_t)tds + i * TD_SIZE_ALIGNED);
        td->link = i + 1 == td_count ? UHCI_PTR_TERM :
                   (uint32_t)(td_phy + (i + 1) * TD_SIZE_ALIGNED);
        td->ctrl_status = TD_CTL_NORMAL_CTRL_USE;
        if (i == 0) {
            td->packed_header = TD_PH(8, 0, 0, TD_PH_PID_SETUP, address);
            td->buffer = (uint32_t)req->control.dma_phy;
        } else if (i <= data_tds) {
            uint32_t offset = (i - 1) * packet;
            uint32_t chunk = len - offset;
            if (chunk > packet) chunk = packet;
            uint8_t pid = req->control.dir ? 0x69 : 0xe1;
            td->packed_header = TD_PH(chunk, i & 1, 0, pid, address);
            td->buffer = (uint32_t)(req->control.dma_phy + 8 + offset);
            if (req->control.dir)
                td->ctrl_status |= TD_CTL_SHORT_PACK;
        } else {
            uint8_t pid = len && req->control.dir ? 0xe1 : 0x69;
            td->packed_header = TD_PH(0, 1, 0, pid, address);
        }
    }

    clflush_range(dma, len + 8);
    clflush_range(tds, req->page_num << 12);
    req->td_head = tds;
    req->last_td = (void *)((uintptr_t)tds + (td_count - 1) * TD_SIZE_ALIGNED);
    req->td_count = td_count;
    req->control.actual_length = len;
    return 0;
}

static int uhci_build_interrupt_request(uhci_request_t *req)
{
    if (!req->dev || !req->dev->is_hub || !req->interrupt.data ||
        !req->interrupt.length ||
        req->interrupt.length > req->dev->hub_interrupt_packet ||
        req->interrupt.length > UHCI_BOUNCE_PACKET_MAX)
        return -1;

    uint64_t td_phy = alloc_n_pages_4k_dma32(1);
    if (!td_phy) return -1;
    uint64_t dma_phy = alloc_n_pages_4k_dma32(1);
    if (!dma_phy) {
        free_n_pages_4k(1, td_phy);
        return -1;
    }

    struct uhci_td *td = easy_phy2linear(td_phy);
    memset(td, 0, sizeof(*td));
    td->link = UHCI_PTR_TERM;
    td->ctrl_status = TD_CTL_NORMAL_CTRL_USE;
    td->packed_header = TD_PH(req->interrupt.length,
                              req->interrupt.toggle,
                              req->dev->hub_interrupt_in,
                              0x69, req->dev->address);
    td->buffer = (uint32_t)dma_phy;
    clflush_range(easy_phy2linear(dma_phy), req->interrupt.length);
    clflush(td);
    req->page_num = 1;
    req->td_head = td;
    req->last_td = td;
    req->td_count = 1;
    req->interrupt.dma_phy = dma_phy;
    return 0;
}

static int uhci_build_request(uhci_request_t *req) {
    INIT_LIST_HEAD(&req->bounce_list);
    if (req->type == UHCI_REQ_CONTROL)
        return uhci_build_control_request(req);
    if (req->type == UHCI_REQ_INTERRUPT_IN)
        return uhci_build_interrupt_request(req);
    if (req->type == UHCI_REQ_BULK) {
        if (!req->dev)
            return -1;
        struct usb_device *dev = req->dev;
        int data_len;
        if (req->bulk.count){
            if (!dev->block_size ||
                req->bulk.count > UHCI_RW_CHUNK_BYTES / dev->block_size)
                return -1;
            data_len = req->bulk.count * dev->block_size;
        }else{
            data_len = (int)req->bulk.data_len;
        }
        if (data_len < 0 || data_len > UHCI_RW_CHUNK_BYTES ||
            (data_len && !req->bulk.buffer))
            return -1;
        int dir = req->bulk.write ? 0 : 1;
        req->bulk.data_expected_bytes = data_len;
        req->bulk.short_data_bytes = 0;
        int max_packet = dir ? dev->bulk_in_packet : dev->bulk_out_packet;
        if (max_packet <= 0 || max_packet > UHCI_BOUNCE_PACKET_MAX)
            return -1;
        int remaining = data_len;
        struct uhci_td *td_cbw, *td_csw, *prev_td = NULL;
        uint8_t dev_addr = dev->address;

        int td_count = (remaining + max_packet - 1) / max_packet; // 需要的数据 TD 数量
        req->page_num = (td_count + 2 + NUM_OF_TD_IN_4K_PAGE - 1) / NUM_OF_TD_IN_4K_PAGE;

        uint64_t phy_mem = alloc_n_pages_4k_dma32(req->page_num);
        if (!phy_mem)
            return -1;
        if (data_len && uhci_data_uses_high_memory(
                (uint64_t)req->bulk.buffer, req->bulk.cr3, data_len)) {
            req->bulk.dma_pages = (data_len + 4095) / 4096;
            req->bulk.dma_phy = alloc_n_pages_4k_dma32(req->bulk.dma_pages);
            if (!req->bulk.dma_phy) {
                free_n_pages_4k(req->page_num, phy_mem);
                return -1;
            }
            void *dma = easy_phy2linear(req->bulk.dma_phy);
            if (req->bulk.write)
                uhci_copy_user_packet((uint64_t)req->bulk.buffer,
                                      req->bulk.cr3, dma, data_len, false);
            else
                memset(dma, 0, data_len);
            clflush_range(dma, data_len);
        }
        uint64_t vir_mem = (uint64_t)easy_phy2linear(phy_mem);
        memset((void *)vir_mem, 0, req->page_num << 12);

        prev_td = td_cbw = (void *)vir_mem;
        //td_cbw->link
        td_cbw->ctrl_status = TD_CTL_NORMAL_BULK_USE;
        td_cbw->packed_header = TD_PH(31, dev->bulk_out_toggle,
                                     dev->bulk_out_ep, 0xE1, dev_addr);
        td_cbw->buffer = (uint32_t)mem_linear2phy_get((uint64_t)req->bulk.cbw,(uint64_t)vir_ptable4);

        uint8_t toggle = dir ? dev->bulk_in_toggle :
                               (dev->bulk_out_toggle ^ 1u);
        
        uint8_t pid = dir ? 0x69 : 0xE1;        // IN or OUT
        uint8_t bulk_ep = dir ? dev->bulk_in_ep : dev->bulk_out_ep;

        // 2. 数据 TD 链
        for (int i = 0; i < td_count; i++) {
            int chunk = (remaining > max_packet) ? max_packet : remaining;
            struct uhci_td *td_data = (void *)((uintptr_t)prev_td + TD_SIZE_ALIGNED);

            td_data->ctrl_status = TD_CTL_NORMAL_BULK_USE;
            td_data->packed_header = TD_PH(chunk,toggle,bulk_ep,pid,dev_addr);
            uint32_t data_offset = data_len - remaining;
            if (req->bulk.dma_phy) {
                td_data->buffer = (uint32_t)(req->bulk.dma_phy + data_offset);
            } else {
                uint64_t data_va = (uint64_t)req->bulk.buffer + data_offset;
                if (uhci_prepare_data_td(req, td_data, data_va, chunk) != 0) {
                    uhci_release_bounces(req, false);
                    free_n_pages_4k(req->page_num, phy_mem);
                    return -1;
                }
            }
            prev_td->link = (uint32_t)(uintptr_t)easy_linear2phy(td_data);
            
            prev_td = td_data;
            remaining -= chunk;
            toggle ^= 1u;
        }

        // 3. 填充 CSW TD
        td_csw = (void *)((uintptr_t)prev_td + TD_SIZE_ALIGNED);
        td_csw->link = UHCI_PTR_TERM;
        td_csw->ctrl_status = TD_CTL_NORMAL_BULK_USE;
        td_csw->packed_header = TD_PH(13,
                                      dir ? toggle : dev->bulk_in_toggle,
                                      dev->bulk_in_ep, 0x69, dev_addr);
        td_csw->buffer = (uint32_t)mem_linear2phy_get((uint64_t)req->bulk.csw,(uint64_t)vir_ptable4);
        prev_td->link = (uint32_t)(uintptr_t)easy_linear2phy(td_csw);
        
        clflush_range(td_cbw, req->page_num << 12);
        clflush_range(req->bulk.cbw,32);

        // 设置请求的 TD 头和尾
        req->td_head = td_cbw;
        req->last_td = td_csw;
        req->td_count = td_count + 2;
        return 0;
    }
    return -1;
}

// 添加状态打印函数
UNUSED static void uhci_dump_controller_status(struct uhci_controller *hc) {
    uint16_t usbcmd = io_inword(hc->io_base + UHCI_USBCMD);
    uint16_t usbsts = io_inword(hc->io_base + UHCI_USBSTS);
    uint16_t frnum  = io_inword(hc->io_base + UHCI_FRNUM);
    wb_printf("[UHCI] CMD=0x%x STS=0x%x FRNUM=%d\n", usbcmd, usbsts, frnum);
    if (usbsts & STS_HCHALTED) wb_printf("  HALTED");
    if (usbsts & STS_USBERR)   wb_printf("  USBERR");
    if (usbsts & STS_RD)        wb_printf("  RD");
    if (usbsts & STS_HSE)       wb_printf("  HSE");
    if (usbsts & STS_IOC)       wb_printf("  IOC");
    wb_printf("\n");
}

#define UHCI_TD_FATAL (TD_CTL_STALLED | TD_CTL_DATA_BUFFER_ERR | \
                       TD_CTL_BUBBLE_DETECTED | TD_CTL_TIMEOUT_CRC | \
                       TD_CTL_STUFF_ERROR)

/* -1: error, 0: pending, 1: done, 2: control IN short, 3: bulk IN short. */
static int uhci_request_progress(uhci_request_t *req)
{
    for (uint32_t i = 0; i < req->td_count; i++) {
        const struct uhci_td *td = (const void *)((uintptr_t)req->td_head +
                                                   i * TD_SIZE_ALIGNED);
        uint32_t status = td->ctrl_status;
        if (!(status & TD_CTL_ACTIVE) && (status & UHCI_TD_FATAL))
            return -1;
    }
    if (req->type == UHCI_REQ_CONTROL && req->control.dir &&
        !req->control.short_seen) {
        uint32_t packet = req->control.max_packet;
        uint32_t data_tds = req->td_count - 2;
        for (uint32_t i = 1; i <= data_tds; i++) {
            const struct uhci_td *td = (const void *)((uintptr_t)req->td_head +
                                                       i * TD_SIZE_ALIGNED);
            uint32_t status = td->ctrl_status;
            if (status & TD_CTL_ACTIVE) break;
            uint32_t expected = (td->packed_header >> 21) + 1;
            uint32_t actual = (status + 1) & 0x7ff;
            if (actual < expected) {
                req->control.actual_length = (i - 1) * packet + actual;
                return 2;
            }
        }
    }
    if (req->type == UHCI_REQ_BULK && !req->bulk.write &&
        !req->bulk.short_seen) {
        uint32_t completed_bytes = 0;
        for (uint32_t i = 1; i + 1 < req->td_count; i++) {
            const struct uhci_td *td = (const void *)((uintptr_t)req->td_head +
                                                       i * TD_SIZE_ALIGNED);
            uint32_t status = td->ctrl_status;
            if (status & TD_CTL_ACTIVE) break;
            uint32_t expected = ((td->packed_header >> 21) & 0x7ff) + 1;
            uint32_t actual = (status + 1) & 0x7ff;
            if (actual > expected ||
                completed_bytes + actual > req->bulk.data_expected_bytes)
                return -1;
            completed_bytes += actual;
            if (actual < expected) {
                req->bulk.short_data_bytes = completed_bytes;
                req->bulk.short_td_index = i;
                req->bulk.short_next_toggle =
                    ((td->packed_header >> 19) & 1u) ^ 1u;
                return 3;
            }
        }
    }
    return (req->last_td->ctrl_status & TD_CTL_ACTIVE) ? 0 : 1;
}

static int uhci_complete_interrupt(uhci_request_t *req, uint32_t status)
{
    uint32_t actual = (status + 1) & 0x7ff;
    if (actual > req->interrupt.length)
        return -1;
    req->interrupt.actual_length = actual;
    return 0;
}

/* A TD can complete between the last progress check and unlink. Recheck only
 * after the frame barrier, or the endpoint data toggle could be lost. */
static void uhci_finish_retiring_interrupt(uhci_request_t *req)
{
    if (req->type != UHCI_REQ_INTERRUPT_IN || req->status != -2)
        return;
    int progress = uhci_request_progress(req);
    if (progress < 0)
        req->status = -1;
    else if (progress > 0)
        req->status = uhci_complete_interrupt(req,
                                              req->last_td->ctrl_status);
}

/* The QH has been unlinked for two frames. Count only TDs the controller
 * actually completed; a short IN may leave later DATA TDs active. */
static int uhci_finish_retiring_bulk(uhci_request_t *req)
{
    if (req->type != UHCI_REQ_BULK || req->status != 0) return 0;
    if (!req->dev || req->td_count < 2 ||
        (req->bulk.short_seen &&
         (req->bulk.short_td_index == 0 ||
          req->bulk.short_td_index + 1 >= req->td_count)))
        return -1;
    uint8_t in_toggle = req->dev->bulk_in_toggle;
    uint8_t out_toggle = req->dev->bulk_out_toggle;
    for (uint32_t i = 0; i < req->td_count; i++) {
        const struct uhci_td *td = (const void *)((uintptr_t)req->td_head +
                                                   i * TD_SIZE_ALIGNED);
        uint32_t status = td->ctrl_status;
        if (req->bulk.short_seen && i > req->bulk.short_td_index &&
            i + 1 < req->td_count) {
            if (!(status & TD_CTL_ACTIVE)) return -1;
            continue;
        }
        if (status & (TD_CTL_ACTIVE | UHCI_TD_FATAL)) return -1;
        uint8_t pid = td->packed_header & 0xffu;
        uint8_t expected_pid = i == 0 ||
            (req->bulk.write && i + 1 < req->td_count) ? 0xe1 : 0x69;
        if (pid != expected_pid) return -1;
        uint8_t next_toggle = ((td->packed_header >> 19) & 1u) ^ 1u;
        if (pid == 0xe1) out_toggle = next_toggle;
        else in_toggle = next_toggle;
    }
    req->bulk.next_in_toggle = in_toggle;
    req->bulk.next_out_toggle = out_toggle;
    return 0;
}

static int uhci_retire_ready(uint16_t start, uint16_t current, int halted)
{
    return halted || (((current - start) & 0x3ff) >= 2);
}

/* Caller holds hc->lock. The request is woken only after frame retirement. */
static void uhci_retire_active_request(struct uhci_controller *hc,
                                       uint64_t now, int status)
{
    uhci_request_t *req = hc->active_req;
    hc->active_req = NULL;
    req->status = status;
    hc->global_qh->vert_link = hc->idle_td_phy;
    clflush(hc->global_qh);
    hc->retire_frame = io_inword(hc->io_base + UHCI_FRNUM) & 0x3ff;
    hc->retire_started_ticks = now;
    hc->retiring_req = req;
}

void uhci_cancel_address(uhci_controller_t *hc, uint8_t address)
{
    if (!hc || !address || address > 127)
        return; /* Address zero is shared during enumeration. */
    spin_lock(&hc->lock);
    hc->blocked_addresses[address] = 1;
    list_head_t *pos, *next;
    list_for_each_safe(pos, next, &hc->req_queue) {
        uhci_request_t *req = container_of(pos, uhci_request_t, list);
        if (uhci_request_address(req) != address)
            continue;
        list_del_init(&req->list);
        req->status = -1;
        req->finished = 1;
        wake_up_all(&req->wq);
    }
    if (hc->active_req &&
        uhci_request_address(hc->active_req) == address)
        uhci_retire_active_request(hc, hpet_time_ns(), -1);
    if (hc->retiring_req &&
        uhci_request_address(hc->retiring_req) == address)
        hc->retiring_req->status = -1;
    spin_unlock(&hc->lock);
}

/* Caller holds hc->lock. Keep the active DMA pages until HCHalted is observed. */
static int uhci_fail_controller(struct uhci_controller *hc, uint64_t now)
{
    int first_failure = !hc->failed;
    hc->failed = 1;
    if (first_failure) {
        uint16_t cmd = io_inword(hc->io_base + UHCI_USBCMD);
        io_outword(hc->io_base + UHCI_USBCMD, cmd & ~CMD_RUN);
    }

    if (hc->active_req) {
        uhci_retire_active_request(hc, now, -1);
    }
    if (hc->retiring_req)
        hc->retiring_req->status = -1;

    while (!list_empty(&hc->req_queue)) {
        list_head_t *first = hc->req_queue.next;
        list_del_init(first);
        uhci_request_t *req = container_of(first, uhci_request_t, list);
        req->status = -1;
        req->finished = 1;
        wake_up_all(&req->wq);
    }
    return first_failure;
}

static int uhci_request_timeout(struct uhci_controller *hc, uint64_t now)
{
    if (hc->active_req->type == UHCI_REQ_INTERRUPT_IN) {
        /* NAK is normal for a quiet Hub; retire without stopping the HCD. */
        uhci_retire_active_request(hc, now, -2);
        return 0;
    }
    return uhci_fail_controller(hc, now);
}

static void uhci_yield_interrupt_to_queue(struct uhci_controller *hc,
                                           uint64_t now)
{
    if (hc->active_req && hc->active_req->type == UHCI_REQ_INTERRUPT_IN &&
        !list_empty(&hc->req_queue))
        uhci_retire_active_request(hc, now, -2);
}

void uhci_kernel_thread(void) {
    while (1) {
        struct uhci_controller *hc;
        bool active_any = false;
        // 遍历所有 UHCI 控制器
        list_for_each_entry(hc, &uhci_controllers, uhci_controller_list) {
            spin_lock(&hc->lock);
            uint64_t now = hpet_time_ns();
            uint16_t controller_status = io_inword(hc->io_base + UHCI_USBSTS);
            int report_failure = 0;
            uint16_t frame = io_inword(hc->io_base + UHCI_FRNUM) & 0x3ff;
            int halted = !!(controller_status & STS_HCHALTED);
            int retire_ready = hc->retiring_req &&
                               uhci_retire_ready(hc->retire_frame, frame,
                                                 halted);

            if (controller_status & (STS_HSE | STS_HCPE | STS_HCHALTED))
                report_failure = uhci_fail_controller(hc, now);
            else if (hc->retiring_req && !retire_ready &&
                     usb_hcd_timed_out(hc->retire_started_ticks, now,
                                       USB_HCD_RETIRE_TIMEOUT_SECONDS * 1000000000ULL))
                report_failure = uhci_fail_controller(hc, now);

            if (hc->failed && !list_empty(&hc->req_queue))
                uhci_fail_controller(hc, now); // 拒绝失败后新入队的请求

            if (hc->retiring_req) {
                if ((hc->failed && halted) ||
                    (!hc->failed && retire_ready)) {
                    uhci_request_t *retired = hc->retiring_req;
                    hc->retiring_req = NULL;
                    uhci_finish_retiring_interrupt(retired);
                    if (uhci_finish_retiring_bulk(retired) != 0)
                        retired->status = -1;
                    uhci_release_bounces(retired, retired->status == 0);
                    uhci_destroy_request(retired);
                    retired->finished = 1;
                    wake_up_all(&retired->wq);
                }
            }

            /* A quiet Hub endpoint must not hold control or bulk I/O behind
             * its 100 ms poll deadline. The normal frame barrier follows. */
            uhci_yield_interrupt_to_queue(hc, now);

            // 1. 检查当前活动请求是否完成
            if (hc->active_req) {
                uhci_request_t *req = hc->active_req;
                struct uhci_td *last = req->last_td;  // 最后一个 TD

                int progress = uhci_request_progress(req);
                if (progress == 2) {
                    req->control.short_seen = 1;
                    hc->global_qh->vert_link =
                        (uint32_t)(uintptr_t)easy_linear2phy(req->last_td);
                    clflush(hc->global_qh);
                    progress = 0;
                }
                if (progress == 3) {
                    req->bulk.short_seen = 1;
                    req->last_td->packed_header =
                        (req->last_td->packed_header & ~(1u << 19)) |
                        ((uint32_t)req->bulk.short_next_toggle << 19);
                    clflush(req->last_td);
                    hc->global_qh->vert_link =
                        (uint32_t)(uintptr_t)easy_linear2phy(req->last_td);
                    clflush(hc->global_qh);
                    progress = 0;
                }
                if (progress == 0 &&
                    usb_hcd_timed_out(req->started_ticks, now,
                                      (req->type == UHCI_REQ_INTERRUPT_IN ?
                                       1000000000ULL / 10 :
                                       USB_HCD_REQUEST_TIMEOUT_SECONDS * 1000000000ULL))) {
                    report_failure = uhci_request_timeout(hc, now);
                }
                if (progress != 0) {
                    uint32_t status = last->ctrl_status;
                    req->status = progress < 0 ? -1 : 0;
                    if (req->type == UHCI_REQ_INTERRUPT_IN && progress > 0)
                        req->status = uhci_complete_interrupt(req, status);
                    if (req->type == UHCI_REQ_BULK && progress > 0) {
                        uint32_t actual = (status + 1) & 0x7ff;
                        req->bulk.csw_actual_length = actual <= USB_BOT_CSW_LENGTH ? actual : 0;
                    }
                    uhci_retire_active_request(hc, now, req->status);
                }
            }

            // 2. 如果没有活动请求且队列非空，启动下一个
            if (!hc->failed && !hc->active_req && !hc->retiring_req &&
                !list_empty(&hc->req_queue)) {
                // 从队列头部取出一个请求
                list_head_t *first = hc->req_queue.next;
                list_del_init(first);
                uhci_request_t *req = container_of(first, uhci_request_t, list);

                // 构建 TD 链（内部会使用 req->cr3 转换用户缓冲区地址）
                if (uhci_build_request(req) == 0) {
                    uint32_t td_head_phys = (uint32_t)(uintptr_t)easy_linear2phy(req->td_head);
                    hc->global_qh->vert_link = td_head_phys & ~0xF;  // 确保低4位清零
                    clflush(hc->global_qh);
                    hc->active_req = req;               // 设为活动请求
                    req->started_ticks = now;
                } else {
                    // 构建失败，直接结束请求
                    req->finished = 1;
                    req->status = -1;
                    wake_up_all(&req->wq);
                }
            }

            active_any |= hc->active_req || hc->retiring_req ||
                          !list_empty(&hc->req_queue);
            spin_unlock(&hc->lock);
            if (report_failure)
                wb_printf("[ UHCI  ] controller failed; waiting for HCHalted before DMA reclaim\n");
        }
        /* Poll an active transfer promptly, but do not wake an idle CPU
         * every millisecond while no request is outstanding. */
        (void)sys_sleep_ms(active_any ? 5 : 20);
    }
}
