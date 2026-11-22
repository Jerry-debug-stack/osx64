#ifndef OS_CPU_H 
#define OS_CPU_H

#include <stdint.h>
#include "const.h"
#include "lib/my_list.h"
#include "task.h"
#include "protect.h"

#include <stdint.h>

typedef struct
{
    uint64_t *gdt_table;
    uint64_t *idt_table;
    uint32_t *gdt_ptr;
    uint32_t *idt_ptr;
    tss_t *tss;
    volatile uint32_t *local_apic;  // Each CPU owns its xAPIC MMIO base.
    pcb_t* now_running;
    pcb_t* idle;
    uint32_t resched_flags;  // Atomic requests published after ready-list insertion.
    uint8_t idle_hint;       // Atomic hint for remote wakeups.
    uint8_t io_preempt_used; // Local CPU: at most one early I/O preemption per tick.
    uint64_t irq_timer_count;
    uint64_t irq_idle_ticks;
    uint64_t irq_keyboard_count;
    uint64_t irq_ahci_count;
    uint64_t irq_net_count;
    uint64_t irq_ahci_samples;
    uint64_t irq_ahci_sample_ticks;
    uint64_t irq_net_samples;
    uint64_t irq_net_sample_ticks;
    uint64_t resched_ipi_sent;
    uint64_t resched_ipi_received;
    uint64_t resched_ipi_failed;
    uint64_t io_preemptions;
    uint64_t idle_wakeups;
    uint64_t io_wakeup_seen;
    uint64_t io_wakeup_samples;
    uint64_t io_wakeup_latency_ticks;
    uint64_t io_wakeup_latency_max_ticks;
    uint32_t total_ready_num;  // Runtime accesses hold ready_list.lock.
    spin_list_head_t ready_list;
    uint32_t time_intr_reenter;
    spin_list_head_t timer_list;
} CPU_ITEM;

typedef struct
{
    uint32_t total_num;
    uint32_t physic_apic_id[MAX_CPU_NUM];
    CPU_ITEM items[MAX_CPU_NUM];
} GLOBAL_CPU;

uint32_t get_logic_cpu_id(void);
uint32_t get_apic_id(void);

#endif
