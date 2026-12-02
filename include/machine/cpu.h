#ifndef OS_CPU_H 
#define OS_CPU_H

#include <stdint.h>
#include "const.h"
#include "lib/my_list.h"
#include "task.h"
#include "protect.h"

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef struct
{
    uint32_t logic_id;
    uint32_t apic_id;
    uint64_t *gdt_table;
    uint64_t *idt_table;
    uint32_t *gdt_ptr;
    uint32_t *idt_ptr;
    tss_t *tss;
    void *ap_boot_stack;
    uint64_t tsc_hz;
    bool has_tsc_deadline;
    bool has_invariant_tsc;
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
    uint64_t last_load_balance_ns;
    uint64_t armed_deadline_ns;
    uint64_t timer_type_count[8];
    uint64_t timer_early_count;
    spin_list_head_t timer_list;
    uint8_t need_yield;
    uint8_t debug_core;
    uint8_t sched_expired;
    uint32_t debug_sched_stage;
    uint64_t debug_will_ptr;
    int debug_will_pid;
    uint32_t debug_will_state;
    uint64_t load_pull_count;
    uint64_t load_pull_tasks;
    uint64_t timer_migrate_count;
    uint64_t lazy_rearm_count;
    uint64_t tlb_generation_seen;
} CPU_ITEM;

typedef struct
{
    uint32_t total_num;
    uint32_t physic_apic_id[MAX_CPU_NUM];
    CPU_ITEM items[MAX_CPU_NUM];
} GLOBAL_CPU;

uint32_t get_logic_cpu_id_bootstrap(void);
uint32_t get_apic_id(void);
void init_cpu_local(uint32_t id);
void calibrate_cpu_tsc(uint32_t id);
void init_tsc_timer(uint32_t id);
void arm_tsc_timer(CPU_ITEM *cpu);
void timer_list_insert(CPU_ITEM *cpu, timer_t *timer);

static inline uint64_t rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static inline uint32_t get_logic_cpu_id(void)
{
    uint32_t id;
    __asm__ __volatile__("movl %%gs:%c1, %0"
                         : "=r"(id)
                         : "i"(offsetof(CPU_ITEM, logic_id)));
    return id;
}

#endif
