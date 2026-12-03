#ifndef OS_CONST_H
#define OS_CONST_H
#include <stdint.h>
#include <stddef.h>
#include "user_layout.h"
#include "usyscall_nr.h"

#define HPET_FALLBACK_HZ 5000
#define SCHED_QUANTUM_NS (2ULL * 1000 * 1000)
#define LOAD_BALANCE_NS (64ULL * 200 * 1000)

#define VIRTUAL_ADDR_0 0xffff800000000000
#define PHYSIC_ADDR_AP_CODE_DATA 0x10000

#define VIRTUAL_ADDR_USER_HIGHEST USER_STACK_TOP
#define VIRTUAL_ADDR_USER_ELF_HIGHEST USER_ELF_END

#define easy_phy2linear(addr) (void *)((uint64_t)(addr) + VIRTUAL_ADDR_0)
#define easy_linear2phy(addr) (void *)((uint64_t)(addr) - VIRTUAL_ADDR_0)
uint64_t mem_linear2phy_get(uint64_t addr, uint64_t cr3);
int copy_to_user(void *dest, const void *source, size_t length);
/* Return-to-user paths with interrupts disabled must never sleep. */
int copy_to_user_nofault(void *dest, const void *source, size_t length);
int put_user(char num, char *buf);

#define halt()                                                                                     \
    do {                                                                                           \
        __asm__ __volatile__("cli;hlt");                                                           \
    } while (1);

#define container_of(ptr, type, member)                                                            \
    ({                                                                                             \
        const typeof(((type *)0)->member) *__mptr = (ptr);                                         \
        (type *)((char *)__mptr - offsetof(type, member));                                         \
    })

#define SELECTOR_KERNEL_CS (0x1 << 3)
#define SELECTOR_KERNEL_DS (0x2 << 3)
#define SELECTOR_APPLICATION_CS ((0x03 << 3) | 0x3)
#define SELECTOR_APPLICATION_DS ((0x04 << 3) | 0x3)

#define SYSCALL_INTERRUPT_VECTOR 0x80
#define MAX_SYSCALL_NUM OS_SYS_LIMIT

#define MULTI_CORE_BALANCE_DELTA 1
#define MULTI_CORE_BALANCE_BATCH 8

#ifdef __GNUC__
#define UNUSED __attribute__((unused))
#else
#define UNUSED
#endif

#define MAX_CPU_NUM 32
#define DEFAULT_PCB_SIZE 16 * 1024

#endif
