#include "machine/apic.h"
#include "const.h"
#include "machine/pcie/pcie.h"
#include "mm/mm.h"
#include "protect.h"
#include "lib/string.h"
#include "view/view.h"
#include "machine/cpu.h"
extern GLOBAL_CPU *cpus;

IO_APIC IoAPIC;

uint8_t bsp_apic_id(void)
{
    return (uint8_t)IoAPIC.BspApicId;
}

uint32_t irq_cpu_for_device(enum irq_device_role role)
{
    if (role == IRQ_DEVICE_AHCI && cpus->total_num >= 2)
        return 1;
    if (role == IRQ_DEVICE_NET && cpus->total_num >= 3)
        return 2;
    return 0;
}

static volatile uint32_t *current_local_apic(void)
{
    return cpus->items[get_logic_cpu_id()].local_apic;
}

void make_idt_descriptor(uint64_t* idt_table, uint32_t n, uint64_t addr, uint64_t ist, uint64_t dpl, uint64_t type);
static void default_intr_soft(void);

static void write_io_apic(uint64_t Register, uint64_t Data);
static uint64_t read_io_apic(uint64_t Register);

uint64_t intr_handler[IRQ_HANDLER_COUNT];

uint64_t local_apic_physical_address(void) {
    uint64_t msr_value;
    uint64_t phys_addr;
    uint32_t low, high;
    /* rdmsr writes EDX:EAX; =A does not describe both outputs on x86-64. */
    asm volatile("rdmsr" : "=a" (low), "=d" (high) : "c" (MSR_IA32_APIC_BASE));
    msr_value = ((uint64_t)high << 32) | low;
    if (!(msr_value & (1 << 11))) {
        phys_addr = PHYSIC_ADDR_LOCAL_APIC;
    } else {
        phys_addr = msr_value & APIC_BASE_MASK;
    }
    return phys_addr;
}

void init_apic_ap(void){
    uint32_t id = get_logic_cpu_id_bootstrap();
    uint64_t apic_phys = local_apic_physical_address();
    volatile uint32_t *local_apic =
        (volatile uint32_t*)easy_phy2linear(apic_phys);
    cpus->items[id].local_apic = local_apic;
    init_cpu_local(id);
    cpus->items[id].apic_id = get_apic_id();
    uint32_t a, b, c, d;
    /* Local APIC */
    __asm__ __volatile__("cpuid;" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "0"(0), "2"(1));
    __asm__ __volatile__("movw %0,%%dx;outb %%al,%%dx;" ::"i"(0x22), "al"(0x70) :);
    __asm__ __volatile__("movw %0,%%dx;outb %%al,%%dx;" ::"i"(0x23), "al"(0x01) :);
    /* Disable i8259a */
    __asm__ __volatile__("movw %0,%%dx;outb %%al,%%dx;" ::"i"(0x21), "al"(0xff) :);
    __asm__ __volatile__("movw %0,%%dx;outb %%al,%%dx;" ::"i"(0xa1), "al"(0xff) :);

    uint32_t low, high;
    uint64_t content;
    __asm__ __volatile__("rdmsr;" : "=a"(low), "=d"(high) : "c"(IA32_APIC_BASE));
    content = (uint64_t)low | ((uint64_t)high << 32) |
              IA32_APIC_BASE_ENABLE_xAPIC;
    __asm__ __volatile__("wrmsr;" :: "a"((uint32_t)content),
                         "d"((uint32_t)(content >> 32)),
                         "c"(IA32_APIC_BASE) : "memory");
    local_apic[SVR] = (local_apic[SVR] & ~0xffU) |
                      SPURIOUS_APIC_VECTOR | SVR_ENABLE_APIC;
    local_apic[LVTTimer] = LVT_MASKED | TIMER_MODE_PERIODIC | INTERRUPT_VECTOR_TIMER;
    local_apic[LVTCMCI] = LVT_MASKED | DILIVERY_MODE_FIXED | 0;
    local_apic[LVTLINT0] = LVT_MASKED | DILIVERY_MODE_FIXED | 0 | INTERRUPT_INPUT_PIN_POSITIVE;
    local_apic[LVTLINT1] = LVT_MASKED | DILIVERY_MODE_FIXED | 0 | INTERRUPT_INPUT_PIN_POSITIVE;
    local_apic[LVTFault] = LVT_MASKED | 0;
    local_apic[LVTPerformance] = LVT_MASKED | DILIVERY_MODE_FIXED | 0;
    local_apic[LVTTemperature] = LVT_MASKED | DILIVERY_MODE_FIXED | 0;
}


void init_apic_bsp(void)
{
    init_apic_ap();
    volatile uint32_t *local_apic =
        cpus->items[get_logic_cpu_id_bootstrap()].local_apic;
    /* I/O APIC */
    IoAPIC.RegisterSelect = (uint32_t*)easy_phy2linear(IO_REGISTER_SELECT);
    IoAPIC.Data = (uint32_t*)easy_phy2linear(IO_WINDOW);
    IoAPIC.BspApicId = (uint64_t)local_apic[LocalAPICId] >> 24;
    IoAPIC.IoEOI = (uint32_t*)easy_phy2linear(IO_EOI_REGISTER);
    uint64_t chip_configuation = (uint64_t)easy_phy2linear(read_pcie(MAKE_PCIE_ADDR(0, 31, 0, 0xf0)) & 0xfffffc000);
    /* OIC寄存器开启IO APIC */
    *((uint32_t*)(chip_configuation + 0x31fe)) = 1 << 8;
    IoAPIC.RTENumber = ((read_io_apic(IO_APIC_VERSION) >> 16) & 0xff) + 1;
    if (IoAPIC.RTENumber < 3 || IoAPIC.RTENumber > IO_APIC_MAX_RTE_COUNT) {
        wb_printf("[ PANIC ] invalid IO APIC RTE count: %lu\n", IoAPIC.RTENumber);
        halt();
    }
    for (unsigned i = 0; i < IRQ_HANDLER_COUNT; i++)
        intr_handler[i] = (uint64_t)default_intr_soft;
    for (uint64_t i = 0; i < IoAPIC.RTENumber; i++) {
        write_io_apic(IO_APIC_REDIRECTION_TABLE_HIGH(i), IoAPIC.BspApicId << 24);
        // Only the first 24 IRQs have IDT stubs; mask every other RTE as well.
        write_io_apic(IO_APIC_REDIRECTION_TABLE_LOW(i), LVT_MASKED |
            (i < IO_APIC_IRQ_COUNT ? 0x20 + i : 0x20));
    }
    /* 对时钟的初始化，直接通过ioapic进行广播 */
    write_io_apic(IO_APIC_REDIRECTION_TABLE_HIGH(2),0xff000000);
    write_io_apic(IO_APIC_REDIRECTION_TABLE_LOW(2),LVT_MASKED | 0x22);
}

/// @brief 设置中断处理程序
/// @param irq 中断号
/// @param addr 处理程序地址
void set_handler(uint64_t irq, uint64_t addr)
{
    if (irq < IO_APIC_IRQ_COUNT && irq < IoAPIC.RTENumber){
        intr_handler[irq] = addr;   
    }
}

int set_msi_handler(uint8_t vector, uint64_t addr)
{
    if (vector < MSI_VECTOR_FIRST ||
        vector >= MSI_VECTOR_FIRST + MSI_VECTOR_COUNT || !addr)
        return -1;
    intr_handler[vector - IRQ_VECTOR_BASE] = addr;
    return 0;
}

/// @brief 不允许某中断
/// @param irq 中断号
void disable_irq(uint16_t irq)
{
    if (irq >= IO_APIC_IRQ_COUNT || irq >= IoAPIC.RTENumber)
        return;
    write_io_apic(IO_APIC_REDIRECTION_TABLE_LOW(irq), (read_io_apic(IO_APIC_REDIRECTION_TABLE_LOW(irq)) | (LVT_MASKED)));
}

/// @brief 允许某中断
/// @param irq
void enable_irq(uint16_t irq)
{
    if (irq >= IO_APIC_IRQ_COUNT || irq >= IoAPIC.RTENumber)
        return;
    write_io_apic(IO_APIC_REDIRECTION_TABLE_LOW(irq), (read_io_apic(IO_APIC_REDIRECTION_TABLE_LOW(irq)) & (~((uint64_t)LVT_MASKED))));
}

void set_EOI(void)
{
    current_local_apic()[EOI] = 0;
}

int apic_send_resched_ipi(uint32_t target_cpu)
{
    if (target_cpu >= cpus->total_num || target_cpu == get_logic_cpu_id())
        return -1;
    volatile uint32_t *apic = current_local_apic();
    /* A failed notification is harmless: the broadcast timer will retry. */
    unsigned tries = 1000;
    while ((apic[ICRbit31to0] & (1U << 12)) && tries--)
        __asm__ volatile("pause");
    if (apic[ICRbit31to0] & (1U << 12)) {
        __atomic_fetch_add(&cpus->items[get_logic_cpu_id()].resched_ipi_failed,
                           1, __ATOMIC_RELAXED);
        return -1;
    }
    apic[ICRbit63to32] = cpus->physic_apic_id[target_cpu] << 24;
    apic[ICRbit31to0] = RESCHED_IPI_VECTOR;
    __atomic_fetch_add(&cpus->items[get_logic_cpu_id()].resched_ipi_sent,
                       1, __ATOMIC_RELAXED);
    return 0;
}

void apic_resched_ipi(void)
{
    __atomic_fetch_add(&cpus->items[get_logic_cpu_id()].resched_ipi_received,
                       1, __ATOMIC_RELAXED);
    set_EOI();
}

/// @brief 默认的中断处理程序
static void default_intr_soft(void)
{
    set_EOI();
}

static inline void write_io_apic(uint64_t Register, uint64_t Data)
{
    __asm__ __volatile__("mfence;" ::: "memory");
    *IoAPIC.RegisterSelect = (uint32_t)Register;
    __asm__ __volatile__("mfence" ::: "memory");
    *IoAPIC.Data = (uint32_t)Data;
}

static inline uint64_t read_io_apic(uint64_t Register)
{
    __asm__ __volatile__("mfence" ::: "memory");
    *IoAPIC.RegisterSelect = (uint32_t)Register;
    __asm__ __volatile__("mfence" ::: "memory");
    return *IoAPIC.Data;
}

uint32_t get_apic_id()
{
    return (current_local_apic()[LocalAPICId] >> 24); /// 这是APIC
}

static void lapic_wait_icr(void)
{
    volatile uint32_t *local_apic = current_local_apic();
    while (local_apic[ICRbit31to0] & (1 << 12))
        __asm__ volatile("pause");
}

#define APIC_ICR_ALL_EXCEPT_SELF (3U << 18)
#define APIC_ICR_INIT (5U << 8)
#define APIC_ICR_STARTUP (6U << 8)
#define APIC_ICR_LEVEL_ASSERT (1U << 14)
#define APIC_ICR_TRIGGER_LEVEL (1U << 15)

static void broadcast_ipi_init(void)
{
    volatile uint32_t *local_apic = current_local_apic();
    local_apic[ICRbit63to32] = 0;
    local_apic[ICRbit31to0] = APIC_ICR_ALL_EXCEPT_SELF | APIC_ICR_INIT |
                             APIC_ICR_LEVEL_ASSERT | APIC_ICR_TRIGGER_LEVEL;
    lapic_wait_icr();
}

static void broadcast_ipi_init_deassert(void){
    volatile uint32_t *local_apic = current_local_apic();
    local_apic[ICRbit63to32] = 0;
    local_apic[ICRbit31to0] = APIC_ICR_ALL_EXCEPT_SELF | APIC_ICR_INIT |
                             APIC_ICR_TRIGGER_LEVEL;
    lapic_wait_icr();
}

static void broadcast_ipi_startup(void)
{
    volatile uint32_t *local_apic = current_local_apic();
    local_apic[ICRbit63to32] = 0;
    local_apic[ICRbit31to0] = APIC_ICR_ALL_EXCEPT_SELF | APIC_ICR_STARTUP |
                             APIC_ICR_LEVEL_ASSERT |
                             (PHYSIC_ADDR_AP_CODE_DATA >> 12);
}

extern uint8_t ap_code_data_start[];

#define AP_BOOT_STACK_SIZE (16 * 1024)
void *ap_boot_stack_tops[256];
uint32_t ap_ready_num;
extern uint64_t *vir_ptable4;

#include "lib/timer.h"

void init_ap(void){
    __atomic_store_n(&ap_ready_num, 0, __ATOMIC_RELAXED);

    /* Each AP needs its own bootstrap stack: APs enter in parallel and use
     * their own stack until asm_task_start() switches to the idle task's
     * kernel stack.  Index by APIC ID, which the AP can read via CPUID
     * before it has a C stack. */
    for (uint32_t i = 1; i < cpus->total_num; i++) {
        CPU_ITEM *cpu = &cpus->items[i];
        void *stack = kmalloc(AP_BOOT_STACK_SIZE);
        if (!stack)
            halt();
        cpu->ap_boot_stack = stack;
        uint32_t apic_id = cpus->physic_apic_id[i] & 0xff;
        ap_boot_stack_tops[apic_id] =
            (void *)(((uintptr_t)stack + AP_BOOT_STACK_SIZE) & ~(uintptr_t)0xf);
    }
    __asm__ __volatile__("mfence" ::: "memory");

    memcpy(easy_phy2linear(PHYSIC_ADDR_AP_CODE_DATA),ap_code_data_start,512);
    /* INIT assert/deassert must retain delivery mode INIT; the former
     * deassert value selected NMI, which left EFI-started APs parked. */
    broadcast_ipi_init();
    hpet_udelay(10000);
    broadcast_ipi_init_deassert();
    __asm__ __volatile__("mfence" ::: "memory");
    broadcast_ipi_startup();
    hpet_udelay(200);
    broadcast_ipi_startup();
    while (cpus->total_num >
           __atomic_load_n(&ap_ready_num, __ATOMIC_ACQUIRE) + 1)
        __asm__ __volatile__("pause");
    for (uint32_t i = 1; i < cpus->total_num; i++) {
        CPU_ITEM *cpu = &cpus->items[i];
        if (cpu->ap_boot_stack) {
            kfree(cpu->ap_boot_stack);
            cpu->ap_boot_stack = NULL;
        }
    }
    wb_printf("[BspCore] All AP start up finished!\n");
    vir_ptable4[0] = 0;
    uint64_t tmp;
    __asm__ __volatile__("movq %%cr3, %0\n\t""movq %0, %%cr3": "=r" (tmp):: "memory");
}
