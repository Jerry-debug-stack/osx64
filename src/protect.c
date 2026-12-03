#include "protect.h"
#include "const.h"
#include "machine/apic.h"
#include "mm/mm.h"
#include "mm/mmap.h"
#include "lib/string.h"
#include "view/view.h"
#include "machine/cpu.h"
#include "machine/msr.h"
#include "lib/klog.h"
#include "lib/io.h"

extern GLOBAL_CPU *cpus;

void init_cpu_local(uint32_t id)
{
    CPU_ITEM *cpu = &cpus->items[id];
    cpu->logic_id = id;
    msr_write(IA32_FS_BASE, 0);
    msr_write(IA32_GS_BASE, (uint64_t)cpu);
    msr_write(IA32_KERNEL_GS_BASE, 0);
}

/* 所有的异常处理函数 */
void Divide_Error(void);
void Debug(void);
void Nmi(void);
void Int3(void);
void Overflow(void);
void Bounds(void);
void UndefinedOpcode(void);
void DevNotAvailable(void);
void DoubleFault(void);
void CoprocessorSegmentOverRun(void);
void InvalidTSS(void);
void SegmentNotPresent(void);
void StackSegmentFault(void);
void GeneralProtection(void);
void PageFault(void);
void x87FPUError(void);
void AlignmentCheck(void);
void MachineCheck(void);
void SIMDException(void);
void VirtualizationException(void);

void intr0(void);
void intr1(void);
void intr2(void);
void intr3(void);
void intr4(void);
void intr5(void);
void intr6(void);
void intr7(void);
void intr8(void);
void intr9(void);
void intr10(void);
void intr11(void);
void intr12(void);
void intr13(void);
void intr14(void);
void intr15(void);
void intr16(void);
void intr17(void);
void intr18(void);
void intr19(void);
void intr20(void);
void intr21(void);
void intr22(void);
void intr23(void);
void intr_resched(void);
void intr_apic_spurious(void);
extern uint64_t msi_intr_stubs[MSI_VECTOR_COUNT];

void syscall_enter(void);

void load_protect(uint32_t *gdt_ptr, uint32_t *idt_ptr);

void make_idt_descriptor(uint64_t *idt_table, uint32_t n, uint64_t addr, uint64_t ist, uint64_t dpl,
                         uint64_t type);

void init_protect(uint8_t is_bsp)
{
    uint32_t id = get_logic_cpu_id_bootstrap();
    CPU_ITEM *cpu = &cpus->items[id];
    uint64_t *gdt_table = cpu->gdt_table = kmalloc(64);
    uint64_t *idt_table = cpu->idt_table = kmalloc(4096);
    uint32_t *gdt_ptr = cpu->gdt_ptr = kmalloc(16);
    uint32_t *idt_ptr = cpu->idt_ptr = kmalloc(32);
    tss_t *tss = cpu->tss = kmalloc(sizeof(tss_t));
    memset(gdt_table, 0, 64);
    memset(idt_table, 0, 4096);
    memset(gdt_ptr, 0, 16);
    memset(idt_ptr, 0, 32);
    memset(tss, 0, sizeof(tss_t));
    gdt_table[1] = ((uint64_t)(ACCESS_ACCESSED | ACCESS_CODE_DATA | ACCESS_CODE |
                               ACCESS_CODE_READABLE | ACCESS_PRESENT | FLAGS_LOOG | ACCESS_SYSTEM))
                   << 32;
    gdt_table[2] =
        ((uint64_t)(ACCESS_ACCESSED | ACCESS_CODE_DATA | ACCESS_DATA | ACCESS_DATA_WRITABLE |
                    ACCESS_PRESENT | ACCESS_DIRECTION_UP | FLAGS_LOOG | ACCESS_SYSTEM))
        << 32;
    gdt_table[3] = ((uint64_t)(ACCESS_ACCESSED | ACCESS_CODE_DATA | ACCESS_CODE |
                               ACCESS_CODE_READABLE | ACCESS_PRESENT | FLAGS_LOOG | ACCESS_DPL3))
                   << 32;
    gdt_table[4] =
        ((uint64_t)(ACCESS_ACCESSED | ACCESS_CODE_DATA | ACCESS_DATA | ACCESS_DATA_WRITABLE |
                    ACCESS_PRESENT | ACCESS_DIRECTION_UP | FLAGS_LOOG | ACCESS_DPL3))
        << 32;
    /* 0x89: present, available 64-bit TSS, DPL 0. */
    gdt_table[5] = (((uint64_t)(tss) & 0xFF000000) << 32) | (0x890000000000) |
                   (((uint64_t)(tss) & 0xFFFFFF) << 16) | (sizeof(tss_t) - 1);
    gdt_table[6] = ((uint64_t)(tss) >> 32) & 0xFFFFFFFF;
    *((uint16_t *)(&gdt_ptr[0])) = 7 * 8 - 1;
    uint64_t gdt_base = (uint64_t)gdt_table;
    /* The base begins two bytes into the 10-byte descriptor pointer. */
    memcpy((uint8_t *)gdt_ptr + 2, &gdt_base, sizeof(gdt_base));
    *((uint16_t *)(&idt_ptr[0])) = 8 * 2 * 256 - 1;
    uint64_t idt_base = (uint64_t)idt_table;
    memcpy((uint8_t *)idt_ptr + 2, &idt_base, sizeof(idt_base));

    /* Only breakpoint and syscall gates may be invoked directly from CPL 3. */
    make_idt_descriptor(idt_table, 0, (uint64_t)Divide_Error, 0, 0, IDT_INTERRUPT_GATE);
    make_idt_descriptor(idt_table, 1, (uint64_t)Debug, 0, 0, IDT_INTERRUPT_GATE);
    make_idt_descriptor(idt_table, 2, (uint64_t)Nmi, 1, 0, IDT_INTERRUPT_GATE);
    make_idt_descriptor(idt_table, 3, (uint64_t)Int3, 0, 3, IDT_INTERRUPT_GATE);
    make_idt_descriptor(idt_table, 4, (uint64_t)Overflow, 0, 0, IDT_INTERRUPT_GATE);
    make_idt_descriptor(idt_table, 5, (uint64_t)Bounds, 0, 0, IDT_INTERRUPT_GATE);
    make_idt_descriptor(idt_table, 6, (uint64_t)UndefinedOpcode, 0, 0, IDT_INTERRUPT_GATE);
    make_idt_descriptor(idt_table, 7, (uint64_t)DevNotAvailable, 0, 0, IDT_INTERRUPT_GATE);
    make_idt_descriptor(idt_table, 8, (uint64_t)DoubleFault, 1, 0, IDT_INTERRUPT_GATE);
    make_idt_descriptor(idt_table, 9, (uint64_t)CoprocessorSegmentOverRun, 0, 0,
                        IDT_INTERRUPT_GATE);
    make_idt_descriptor(idt_table, 10, (uint64_t)InvalidTSS, 1, 0, IDT_INTERRUPT_GATE);
    make_idt_descriptor(idt_table, 11, (uint64_t)SegmentNotPresent, 0, 0, IDT_INTERRUPT_GATE);
    make_idt_descriptor(idt_table, 12, (uint64_t)StackSegmentFault, 0, 0, IDT_INTERRUPT_GATE);
    make_idt_descriptor(idt_table, 13, (uint64_t)GeneralProtection, 0, 0, IDT_INTERRUPT_GATE);
    make_idt_descriptor(idt_table, 14, (uint64_t)PageFault, 0, 0, IDT_INTERRUPT_GATE);
    make_idt_descriptor(idt_table, 16, (uint64_t)x87FPUError, 0, 0, IDT_INTERRUPT_GATE);
    make_idt_descriptor(idt_table, 17, (uint64_t)AlignmentCheck, 0, 0, IDT_INTERRUPT_GATE);
    make_idt_descriptor(idt_table, 18, (uint64_t)MachineCheck, 1, 0, IDT_INTERRUPT_GATE);
    make_idt_descriptor(idt_table, 19, (uint64_t)SIMDException, 0, 0, IDT_INTERRUPT_GATE);
    make_idt_descriptor(idt_table, 20, (uint64_t)VirtualizationException, 0, 0, IDT_INTERRUPT_GATE);
    make_idt_descriptor(idt_table, SYSCALL_INTERRUPT_VECTOR, (uint64_t)syscall_enter, 0, 3,
                        IDT_INTERRUPT_GATE);
    if (is_bsp) {
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_8259A_MASTER, (unsigned long)intr0, 0, 0,
                            IDT_INTERRUPT_GATE);
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_KEYBOARD, (unsigned long)intr1, 0, 0,
                            IDT_INTERRUPT_GATE);
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_TIMER, (unsigned long)intr2, 0, 0,
                            IDT_INTERRUPT_GATE);
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_SERIAL_2_4, (unsigned long)intr3, 0, 0,
                            IDT_INTERRUPT_GATE);
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_SERIAL_1_3, (unsigned long)intr4, 0, 0,
                            IDT_INTERRUPT_GATE);
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_PARALLEL_2, (unsigned long)intr5, 0, 0,
                            IDT_INTERRUPT_GATE);
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_CDROM, (unsigned long)intr6, 0, 0,
                            IDT_INTERRUPT_GATE);
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_PARALLEL_1, (unsigned long)intr7, 0, 0,
                            IDT_INTERRUPT_GATE);
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_RTC_HPET_1, (unsigned long)intr8, 0, 0,
                            IDT_INTERRUPT_GATE);
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_9, (unsigned long)intr9, 0, 0,
                            IDT_INTERRUPT_GATE);
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_10, (unsigned long)intr10, 0, 0,
                            IDT_INTERRUPT_GATE);
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_HPET_2, (unsigned long)intr11, 0, 0,
                            IDT_INTERRUPT_GATE);
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_HPET_3_MOUSE_PS2, (unsigned long)intr12, 0,
                            0, IDT_INTERRUPT_GATE);
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_FERR_DMA, (unsigned long)intr13, 0, 0,
                            IDT_INTERRUPT_GATE);
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_MASTER_SATA, (unsigned long)intr14, 0, 0,
                            IDT_INTERRUPT_GATE);
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_SLAVE_SATA, (unsigned long)intr15, 0, 0,
                            IDT_INTERRUPT_GATE);
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_PIRQA, (unsigned long)intr16, 0, 0,
                            IDT_INTERRUPT_GATE);
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_PIRQB, (unsigned long)intr17, 0, 0,
                            IDT_INTERRUPT_GATE);
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_PIRQC, (unsigned long)intr18, 0, 0,
                            IDT_INTERRUPT_GATE);
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_PIRQD, (unsigned long)intr19, 0, 0,
                            IDT_INTERRUPT_GATE);
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_PIRQE, (unsigned long)intr20, 0, 0,
                            IDT_INTERRUPT_GATE);
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_PIRQF, (unsigned long)intr21, 0, 0,
                            IDT_INTERRUPT_GATE);
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_PIRQG, (unsigned long)intr22, 0, 0,
                            IDT_INTERRUPT_GATE);
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_PIRQH, (unsigned long)intr23, 0, 0,
                            IDT_INTERRUPT_GATE);
    } else {
        make_idt_descriptor(idt_table, INTERRUPT_VECTOR_TIMER, (unsigned long)intr2, 0, 0,
                            IDT_INTERRUPT_GATE);
    }
    /* MSI may target any initialized CPU; each has its own IDT. */
    for (unsigned i = 0; i < MSI_VECTOR_COUNT; i++)
        make_idt_descriptor(idt_table, MSI_VECTOR_FIRST + i, msi_intr_stubs[i], 0, 0,
                            IDT_INTERRUPT_GATE);
    make_idt_descriptor(idt_table, RESCHED_IPI_VECTOR, (uint64_t)intr_resched, 0, 0,
                        IDT_INTERRUPT_GATE);
    make_idt_descriptor(idt_table, SPURIOUS_APIC_VECTOR, (uint64_t)intr_apic_spurious, 0, 0,
                        IDT_INTERRUPT_GATE);

    /* APs initialize TSS stacks concurrently; the single-page allocator
     * assumes mm.lock is already held. */
    uint64_t ist_page = alloc_n_pages_4k(1);
    if (!ist_page)
        halt();
    /* IST is a linear stack pointer; the low identity mapping is removed later. */
    tss->ist1 = (uint64_t)easy_phy2linear(ist_page + 0x1000);
    /* With no I/O bitmap in the TSS, CPL3 IN/OUT must fault. */
    tss->io_map_base = sizeof(tss_t);
    load_protect(gdt_ptr, idt_ptr);

    /* Ring-3 data selector keeps user %gs/%fs usable; the bases are MSRs. */
    uint16_t user_data = SELECTOR_APPLICATION_DS;
    __asm__ __volatile__("movw %0, %%fs" ::"r"(user_data));
    __asm__ __volatile__("movw %0, %%gs" ::"r"(user_data));
    cpu->logic_id = id;
    msr_write(IA32_FS_BASE, 0);
    msr_write(IA32_GS_BASE, (uint64_t)cpu);
    msr_write(IA32_KERNEL_GS_BASE, 0);
}

void make_idt_descriptor(uint64_t *idt_table, uint32_t n, uint64_t addr, uint64_t ist, uint64_t dpl,
                         uint64_t type)
{
    if (n >= 256)
        return;
    *(idt_table + 2 * n) = ((addr & 0xFFFF0000) << 32) | (0x800000000000) | (dpl << 45) |
                           (type << 40) | (ist << 32) | (SELECTOR_KERNEL_CS << 16) |
                           (addr & 0xFFFF);
    *(idt_table + 2 * n + 1) = addr >> 32;
}

extern bool multi_core_start;

static bool lazy_user_page_allowed(pcb_t *current, uint64_t address, uint64_t error_no)
{
    if (error_no & (PAGEFAULT_PRESENT | PAGEFAULT_RSVD | PAGEFAULT_INSTRUCTION))
        return false;
    if (address >= USER_HEAP_START && address < USER_HEAP_END)
        return address < current->user_brk;
    if (address >= USER_MMAP_START && address < USER_MMAP_END)
        return vm_address_allowed(current, address, (error_no & PAGEFAULT_WRITE) != 0);
    return address >= USER_STACK_START && address < USER_STACK_TOP;
}

static int map_lazy_user_page(pcb_t *current, uint64_t address, uint64_t error_no)
{
    if (!lazy_user_page_allowed(current, address, error_no))
        return -1;
    void *memory = kmalloc(4096);
    if (!memory)
        return -1;
    memset(memory, 0, 4096);
    bool writable = address < USER_MMAP_START || address >= USER_STACK_START ||
                    vm_address_allowed(current, address, true);
    put_page_4k((uint64_t)easy_linear2phy(memory), address & ~0xfffULL, current->cr3,
                writable ? 1 : 2);
    return 0;
}

static int fault_signal(unsigned long interrupt_num)
{
    switch (interrupt_num) {
        case 0:  /* #DE divide error */
        case 16: /* #MF x87 floating-point error */
        case 19: /* #XM SIMD floating-point error */
            return SIGFPE;
        case 1: /* #DB debug */
        case 3: /* #BP breakpoint */
            return SIGTRAP;
        case 6: /* #UD undefined opcode */
            return SIGILL;
        case 14: /* #PF page fault */
            return SIGSEGV;
        case 17: /* #AC alignment check */
            return SIGBUS;
        default:
            return 0;
    }
}

static registers_t exception_registers(const exception_frame_t *frame)
{
    return (registers_t){
        .ds = frame->ds,
        .es = frame->es,
        .r15 = frame->r15,
        .r14 = frame->r14,
        .r13 = frame->r13,
        .r12 = frame->r12,
        .r11 = frame->r11,
        .r10 = frame->r10,
        .r9 = frame->r9,
        .r8 = frame->r8,
        .rsi = frame->rsi,
        .rdi = frame->rdi,
        .rbp = frame->rbp,
        .rdx = frame->rdx,
        .rcx = frame->rcx,
        .rbx = frame->rbx,
        .rax = frame->rax,
        .rip = frame->rip,
        .cs = frame->cs,
        .rflags = frame->rflags,
        .rsp = frame->rsp,
        .ss = frame->ss,
    };
}

static void store_exception_registers(exception_frame_t *frame, const registers_t *regs)
{
    frame->ds = regs->ds;
    frame->es = regs->es;
    frame->r15 = regs->r15;
    frame->r14 = regs->r14;
    frame->r13 = regs->r13;
    frame->r12 = regs->r12;
    frame->r11 = regs->r11;
    frame->r10 = regs->r10;
    frame->r9 = regs->r9;
    frame->r8 = regs->r8;
    frame->rsi = regs->rsi;
    frame->rdi = regs->rdi;
    frame->rbp = regs->rbp;
    frame->rdx = regs->rdx;
    frame->rcx = regs->rcx;
    frame->rbx = regs->rbx;
    frame->rax = regs->rax;
    frame->rip = regs->rip;
    frame->cs = regs->cs;
    frame->rflags = regs->rflags;
    frame->rsp = regs->rsp;
    frame->ss = regs->ss;
}

void exception_handler(exception_frame_t *frame)
{
    unsigned long interrupt_num = frame->interrupt_num;
    unsigned long error_no = frame->error_no;
    unsigned long rip = frame->rip;
    unsigned long cs = frame->cs;
    unsigned long rflags = frame->rflags;
    unsigned long rsp = frame->rsp;
    unsigned long ss = frame->ss;
    __asm__ __volatile__("cli" ::: "memory");
    if (__atomic_load_n(&multi_core_start, __ATOMIC_ACQUIRE)) {
        pcb_t *current = get_current();
        if (current->is_kernel_thread)
            goto fail;
        bool mapped_eof_fault = false;
        switch (interrupt_num) {
            case 2:
            case 8:
            case 10:
            case 18:
                goto fail;
            case 7:
                uint64_t cr0 = read_cr0();
                cr0 &= ~CR0_TS;
                write_cr0(cr0);
                if (!current->fpu.used_fpu) {
                    __asm__ volatile("fninit");
                    uint32_t mxcsr = 0x1F80;
                    __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr));
                    current->fpu.used_fpu = true;
                } else {
                    asm volatile("fxrstor %0" : : "m"(current->fpu.fpu_save_area));
                }
                current->fpu.fpu_dirty = true;
                return;
            case 14:
                uint64_t fault_address;
                __asm__ __volatile__("mov %%cr2, %0" : "=r"(fault_address));
                int shared_result = vm_shared_fault(current, fault_address, error_no);
                if (shared_result == 0)
                    return;
                if (shared_result == -2)
                    mapped_eof_fault = true;
                if (shared_result != -1)
                    break;
                if (map_lazy_user_page(current, fault_address, error_no) == 0)
                    return;
                break;
            default:
                break;
        }
        /* A user task can fault while executing a syscall in CPL 0. If that
         * fault was not recovered above, exiting the task could abandon a
         * kernel lock it held at the fault site. */
        if ((cs & 3) != 3)
            goto fail;

        int signum = mapped_eof_fault ? SIGBUS : fault_signal(interrupt_num);
        if (signum) {
            uint64_t fault_address = 0;
            if (interrupt_num == 14)
                __asm__ __volatile__("mov %%cr2, %0" : "=r"(fault_address));
            char diagnostic[320];
            uint32_t written = sprintf(
                diagnostic, "sig=%d task=%s intr=%d addr=%#lx err=%#lx rip=%#lx cs=%#lx rsp=%#lx",
                sizeof(diagnostic), signum, current->name, interrupt_num, fault_address, error_no,
                rip, cs, rsp);
            klog_append(KLOG_WARN, "signal", diagnostic, written);
            written = sprintf(diagnostic,
                              "rax=%#lx rbx=%#lx rcx=%#lx rdx=%#lx rbp=%#lx r12=%#lx r13=%#lx "
                              "r14=%#lx r15=%#lx brk=%#lx",
                              sizeof(diagnostic), frame->rax, frame->rbx, frame->rcx, frame->rdx,
                              frame->rbp, frame->r12, frame->r13, frame->r14, frame->r15,
                              current->user_brk);
            klog_append(KLOG_DEBUG, "signal", diagnostic, written);
            registers_t regs = exception_registers(frame);
            signal_dispatch_synchronous(&regs, signum);
            store_exception_registers(frame, &regs);
            return;
        }

        color_printf("[ ERROR ] task named %s exit because of interrupt %d\n[ ERROR ] rip 0x%lx cs "
                     "0x%x rflags 0x%lx rsp:0x%lx ss:0x%x\n",
                     VIEW_COLOR_RED, VIEW_COLOR_WHITE, current->name, interrupt_num, rip, cs,
                     rflags, rsp, ss);
        sys_exit(-1);
    }
fail:
    /* Fatal faults may interrupt the log or console locks.  panic() uses a
     * try-lock for the ring, then writes directly to the emergency UART. */
    if (interrupt_num == 14) {
        uint64_t fault_address;
        __asm__ __volatile__("mov %%cr2, %0" : "=r"(fault_address));
        panic("fatal page fault addr=%#lx intr=%d err=%#lx cs=%#lx rip=%#lx ss=%#lx rsp=%#lx "
              "rflags=%#lx",
              fault_address, interrupt_num, error_no, cs, rip, ss, rsp, rflags);
    }
    panic("fatal exception intr=%d err=%#lx cs=%#lx rip=%#lx ss=%#lx rsp=%#lx rflags=%#lx",
          interrupt_num, error_no, cs, rip, ss, rsp, rflags);
}
