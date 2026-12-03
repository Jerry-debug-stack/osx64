#include <stddef.h>
#include <stdint.h>
#include "const.h"
#include "uconst.h"
#include "lib/io.h"
#include "mm/mm.h"
#include "task.h"

/* Ivy Bridge's RDRAND is a hardware DRBG output. Never substitute a timer,
 * LCG, or uninitialised memory when the CPU does not supply a value. */
#define RANDOM_CALL_MAX 256
#define RDRAND_RETRIES 10

static int rdrand_supported(void)
{
    uint64_t a, b, c, d;
    cpuid(1, &a, &b, &c, &d);
    return (c & (1ULL << 30)) != 0;
}

static int rdrand64(uint64_t *value)
{
    for (unsigned attempt = 0; attempt < RDRAND_RETRIES; attempt++) {
        uint64_t sample;
        unsigned char success;
        __asm__ volatile("rdrand %0; setc %1" : "=r"(sample), "=qm"(success)::"cc");
        if (success) {
            *value = sample;
            return 0;
        }
    }
    return -1;
}

int sys_getrandom(void *user, size_t requested)
{
    if (!requested)
        return 0;
    size_t count = requested < RANDOM_CALL_MAX ? requested : RANDOM_CALL_MAX;
    if (!user_buffer_accessible(get_current()->cr3, user, count, true))
        return OS_ERR_BAD_ADDRESS;
    if (!rdrand_supported())
        return OS_ERR_UNAVAILABLE;

    uint8_t bytes[RANDOM_CALL_MAX];
    size_t filled = 0;
    while (filled < count) {
        uint64_t sample;
        if (rdrand64(&sample)) {
            volatile uint8_t *clear = bytes;
            for (size_t i = 0; i < filled; i++)
                clear[i] = 0;
            return OS_ERR_UNAVAILABLE;
        }
        for (unsigned i = 0; i < 8 && filled < count; i++) {
            bytes[filled++] = (uint8_t)sample;
            sample >>= 8;
        }
    }
    int result = copy_to_user(user, bytes, (uint32_t)count);
    volatile uint8_t *clear = bytes;
    for (size_t i = 0; i < count; i++)
        clear[i] = 0;
    return result ? OS_ERR_BAD_ADDRESS : (int)count;
}
