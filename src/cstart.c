#include "machine/debug.h"
#include "const.h"
#include "mm/tlb_transaction.h"
#include "mm/mmap.h"
#include "multiboot.h"
#include <stdint.h>
#include "view/view.h"
#include "machine/cpu.h"
#include "machine/uart.h"
#include "machine/acpi.h"
#include "machine/apic.h"
#include "fs/pty.h"
#include "fs/fs.h"
#include "task.h"
#include "boot_user_bundle.h"
#include "user_boot.h"
#include "net/net.h"

MULTIBOOT_INFO* global_multiboot_info;
extern GLOBAL_CPU *cpus;

void init_mm(MULTIBOOT_INFO* info);
void parse_cmd_line(MULTIBOOT_INFO *info);
void init_view(MULTIBOOT_INFO* info);
void init_protect(uint8_t is_bsp);
void init_time(void);
void init_keyboard(void);
void init_acpi_madt(void);
void init_task(void);
void init_fs_mem(void);
void enumerate_pcie_devices(void);
void read_partitions(void);
void init_fpu_sse(void);
void real_time_init(void);

_Noreturn void cpu_task_start(void);

bool multi_core_start = false;
bool tty_ready = false;
bool boot_log_copy = true;

_Noreturn void ap_start(void){
    /* multi_core_start is already true; locks in printf/preempt call
     * get_current(), so publish this AP's GS base before any logging. */
    init_cpu_local(get_logic_cpu_id_bootstrap());
    init_apic_ap();
    init_protect(0);
    calibrate_cpu_tsc(get_logic_cpu_id());
    init_tsc_timer(get_logic_cpu_id());
    wb_printf("[AP Core] Core %d started!\n",get_logic_cpu_id());
    init_fpu_sse();
    cpu_task_start();
}

_Noreturn void cstart(MULTIBOOT_INFO* info, uint32_t boot_magic)
{
    uart_init();
    if (boot_magic == MULTIBOOT2_BOOT_MAGIC)
        global_multiboot_info = multiboot2_legacy_info((uint32_t)(uintptr_t)info);
    else if (boot_magic == MULTIBOOT1_BOOT_MAGIC)
        global_multiboot_info = easy_phy2linear((uint64_t)info & 0xffffffff);
    else
        halt();
    if (!global_multiboot_info) {
        static const char invalid[] = "[ PANIC ] invalid Multiboot2 information\n";
        uart_write(invalid, sizeof(invalid) - 1);
        halt();
    }
    init_mm(global_multiboot_info);
    init_view(global_multiboot_info);
    parse_cmd_line(global_multiboot_info);
    init_acpi_madt();
    acpi_power_init();
    init_apic_bsp();
    wb_printf("[SYSTEM ] apic ready\n");
    init_protect(1);
    init_task();
    tlb_transaction_init();
    vm_init();
    init_time();
    debug_core_init();
    init_keyboard();
    wb_printf("[SYSTEM ] task ready\n");
    init_fpu_sse();
    /* Publish initialized per-CPU idle tasks before APs may take locks. */
    __atomic_store_n(&multi_core_start, true, __ATOMIC_RELEASE);
    init_ap();
    real_time_init();
    cpu_task_start();
}

void ahci_kernel_thread(void);
void display_server(UNUSED void *arg);

void mount_root(void);
void uhci_kernel_thread(void);
void uhci_initial_scan(void);
void uhci_topology_thread(void);
void ehci_kernel_thread(void);
void ehci_initial_scan(void);
void ehci_topology_thread(void);
void xhci_topology_thread(void);
void usb_scan_init(void);
void net_poll_thread(void);
void service_runner(UNUSED void *arg);

void init(void){
    wb_printf("[SYSTEM ] enter init progress!\n");
    
    init_fs_mem();
    usb_scan_init();
    enumerate_pcie_devices();

    kernel_thread_link_init_on_cpu("ahci", ahci_kernel_thread, NULL,
                                   irq_cpu_for_device(IRQ_DEVICE_AHCI));
    /* DHCP must receive broadcasts before the interface has an address. */
    kernel_thread_link_init_on_cpu("net", net_poll_thread, NULL,
                                   irq_cpu_for_device(IRQ_DEVICE_NET));
    kernel_thread_link_init("uhci",uhci_kernel_thread,NULL);
    kernel_thread_link_init("ehci",ehci_kernel_thread,NULL);
    
    ehci_initial_scan();
    uhci_initial_scan();

    read_partitions();
    mount_root();
    boot_user_release_init();
    if (boot_user_bundle_mount() != 0) {
        wb_printf("[  BOOT ] user bundle invalid or could not be mounted\n");
        halt();
    }
    boot_public_paths_init();
    /* Early controller and cache workers use the VFS root fallback. Assign
     * per-task cwd/root only after the disk-backed namespace is ready. */
    init_cwd_for_started_tasks(vfs_mgr.root);
    screen_load_font();
    if (pty_init() != 0) {
        wb_printf("[ ERROR ] PTY initialization failed\n");
        halt();
    }

    kernel_thread_link_init("uhci-topology", uhci_topology_thread, NULL);
    kernel_thread_link_init("ehci-topology", ehci_topology_thread, NULL);
    kernel_thread_link_init("xhci-topology", xhci_topology_thread, NULL);

    kernel_thread_link_init("service-runner", service_runner, NULL);
    
    kernel_thread_link_init("display",display_server,NULL);

    while (1)
    {
        sys_waitpid(-1,NULL);
    }
}

void idle(void){
    if (cpus->items[get_logic_cpu_id()].debug_core)
        debug_core_main();
    while(1){
        __asm__ __volatile__("hlt");
    }
}
