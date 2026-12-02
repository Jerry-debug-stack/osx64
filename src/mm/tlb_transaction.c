#include "mm/tlb_transaction.h"
#include "machine/cpu.h"
#include "machine/apic.h"
#include "lib/safelist.h"
#include "mm/mm.h"

extern GLOBAL_CPU *cpus;
void sys_yield(void);

static mutex_t transaction_lock;
static const tlb_invalidation_t *transaction_pages;
static size_t transaction_count;
static uint64_t transaction_generation;

void tlb_transaction_init(void)
{
    mutex_init(&transaction_lock);
}

/* Called after an IRQ, before returning from a syscall, and after a CR3
 * switch. No sleeping or locks: this also runs with interrupts disabled. */
void tlb_safe_point(void)
{
    uint32_t id = get_logic_cpu_id();
    CPU_ITEM *cpu = &cpus->items[id];
    uint64_t generation = __atomic_load_n(&transaction_generation,
                                           __ATOMIC_ACQUIRE);
    if (cpu->tlb_generation_seen == generation)
        return;
    uint64_t current_cr3;
    __asm__ __volatile__("mov %%cr3, %0" : "=r"(current_cr3));
    for (size_t i = 0; i < transaction_count; i++) {
        const tlb_invalidation_t *entry = &transaction_pages[i];
        if ((uint64_t)easy_linear2phy(entry->cr3) == current_cr3)
            __asm__ __volatile__("invlpg (%0)" : : "r"(entry->address)
                                 : "memory");
    }
    __atomic_store_n(&cpu->tlb_generation_seen, generation,
                     __ATOMIC_RELEASE);
}

/* The caller must not hold a spinlock or VFS lock: another CPU may need to
 * reach its return-to-user or timer safe point before it can acknowledge. */
void tlb_transaction_begin(const tlb_invalidation_t *pages, size_t count)
{
    mutex_lock(&transaction_lock);
    transaction_pages = pages;
    transaction_count = count;
    uint64_t generation = __atomic_add_fetch(&transaction_generation, 1,
                                              __ATOMIC_RELEASE);
    tlb_safe_point();
    /* An idle CPU may have disarmed its TSC deadline timer and be in HLT.
     * Wake it explicitly; waiting for a periodic timer would never finish. */
    for (uint32_t id = 0; id < cpus->total_num; id++)
        if (id != get_logic_cpu_id())
            (void)apic_send_resched_ipi(id);
    unsigned attempts = 0;
    for (;;) {
        bool complete = true;
        for (uint32_t id = 0; id < cpus->total_num; id++) {
            if (__atomic_load_n(&cpus->items[id].tlb_generation_seen,
                                __ATOMIC_ACQUIRE) != generation) {
                complete = false;
                if (!(attempts & 127U) && id != get_logic_cpu_id())
                    (void)apic_send_resched_ipi(id);
            }
        }
        if (complete) break;
        attempts++;
        sys_yield();
    }
}

void tlb_transaction_end(void)
{
    transaction_pages = NULL;
    transaction_count = 0;
    mutex_unlock(&transaction_lock);
}
