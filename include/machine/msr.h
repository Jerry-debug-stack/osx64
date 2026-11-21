#ifndef OS_MACHINE_MSR_H
#define OS_MACHINE_MSR_H

#include <stdint.h>

#define IA32_FS_BASE        0xC0000100
#define IA32_GS_BASE        0xC0000101
#define IA32_KERNEL_GS_BASE 0xC0000102
#define IA32_TSC_DEADLINE    0x000006E0

static inline uint64_t msr_read(uint32_t msr)
{
    uint32_t lo, hi;
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}

static inline void msr_write(uint32_t msr, uint64_t value)
{
    __asm__ __volatile__("wrmsr" :: "c"(msr), "a"((uint32_t)value),
                         "d"((uint32_t)(value >> 32)) : "memory");
}

#endif
