#include <stdint.h>
#include <stdbool.h>
#include "view/view.h"
#include "const.h"

// --- HPET 寄存器偏移 (基于你的HPET基地址) ---
#define HPET_GEN_CAP           0x000   // 通用能力寄存器
#define HPET_GEN_CONF          0x010   // 通用配置寄存器
#define HPET_INT_COND          0x020   // 中断状态寄存器
#define HPET_MAIN_COUNTER      0x0F0   // 主计数器
#define TIMER0_CONF_CAP        0x100   // 定时器0的配置/能力
#define TIMER0_COMPARATOR      0x108   // 定时器0的比较器
#define TIMER0_FSB_ADDR         0x110   // Timer 0 FSB中断地址 (如果支持MSI)

// --- HPET 常用位定义 ---
// 通用能力寄存器 (GEN_CAP)
#define HPET_CAP_LEG_RT         (1ULL << 15) // Legacy Replacement 路由能力
#define HPET_CAP_COUNT_SIZE     (1ULL << 13) // 计数器大小 (1=64位, 0=32位)
#define HPET_CAP_NUM_TIM_SHIFT  8            // 定时器数量移位
#define HPET_MAX_PERIOD_FS      100000000U

// 通用配置寄存器 (GEN_CONF)
#define HPET_CONF_ENABLE        (1ULL << 0)  // 主计数器使能
#define HPET_CONF_LEG_RT        (1ULL << 1)  // Legacy Replacement 路由使能

// 定时器配置寄存器 (TIMERn_CONF)
#define HPET_TN_INT_ENABLE      (1ULL << 2)  // 中断使能
#define HPET_TN_PERIODIC        (1ULL << 3)  // 周期性定时器
#define HPET_TN_PER_INT_CAP     (1ULL << 4)  // 支持周期中断
#define HPET_TN_SIZE_CAP        (1ULL << 5)  // 支持32位/64位
#define HPET_TN_SET_ACCUM       (1ULL << 6)  // 设置累计 (周期模式)
#define HPET_TN_32BIT           (1ULL << 8)  // 32位模式
#define HPET_TN_INT_ROUTE_SHIFT 9            // 中断路由移位
#define HPET_TN_INT_ROUTE_MASK  0x3E00        // 中断路由掩码
#define HPET_TN_FSB_ENABLE      (1ULL << 15) // FSB中断使能
#define HPET_TN_FSB_INT_DEL     (1ULL << 16) // FSB中断延迟
#define HPET_TN_TYPE_LEVEL      (1ULL << 1)  // 电平触发 (0=边沿)

uint64_t hpet_base = 0;
uint64_t hpet_frequency_hz;
static uint64_t hpet_counter_mask;

// --- HPET 读写辅助函数 (假设内存映射) ---
static inline uint64_t hpet_read(int reg) {
    return *(volatile uint64_t*)(hpet_base + reg);
}

static inline void hpet_write(int reg, uint64_t val) {
    *(volatile uint64_t*)(hpet_base + reg) = val;
}

static uint64_t hpet_elapsed(uint64_t start, uint64_t now) {
    return (now - start) & hpet_counter_mask;
}

uint64_t hpet_counter_now(void)
{
    return hpet_read(HPET_MAIN_COUNTER);
}

uint64_t hpet_elapsed_ticks(uint64_t start, uint64_t end)
{
    return hpet_elapsed(start, end);
}

uint64_t hpet_counter_frequency_hz(void)
{
    return hpet_frequency_hz;
}

uint64_t hpet_time_ns(void)
{
    if (!hpet_frequency_hz)
        return 0;
    uint64_t ticks = hpet_counter_now();
    uint64_t seconds = ticks / hpet_frequency_hz;
    uint64_t remainder = ticks % hpet_frequency_hz;
    return seconds * 1000000000ULL +
           (remainder * 1000000000ULL) / hpet_frequency_hz;
}

uint64_t hpet_elapsed_ms(uint64_t start, uint64_t end)
{
    return hpet_elapsed(start, end) * 1000 / hpet_frequency_hz;
}

// --- HPET 初始化函数 ---
int init_hpet_timer(void) {
    uint64_t cap = hpet_read(HPET_GEN_CAP);
    uint32_t period_fs = cap >> 32;
    if (!period_fs || period_fs > HPET_MAX_PERIOD_FS)
        return -1;

    hpet_frequency_hz = 1000000000000000ULL / period_fs;
    hpet_counter_mask = cap & HPET_CAP_COUNT_SIZE ? UINT64_MAX : UINT32_MAX;

    /* HPET is a clocksource now.  Keep comparator 0 masked and never route
     * it through the I/O APIC; per-CPU TSC-deadline timers are the only
     * periodic interrupt source. */
    uint64_t timer_conf = hpet_read(TIMER0_CONF_CAP);
    timer_conf &= ~(HPET_TN_INT_ENABLE | HPET_TN_PERIODIC | HPET_TN_SET_ACCUM |
                    HPET_TN_32BIT | HPET_TN_INT_ROUTE_MASK | HPET_TN_FSB_ENABLE |
                    HPET_TN_TYPE_LEVEL);
    hpet_write(TIMER0_CONF_CAP, timer_conf);

    uint64_t global_conf = hpet_read(HPET_GEN_CONF) &
                           ~(HPET_CONF_ENABLE | HPET_CONF_LEG_RT);
    hpet_write(HPET_GEN_CONF, global_conf);
    hpet_write(HPET_MAIN_COUNTER, 0);
    hpet_write(HPET_GEN_CONF, global_conf | HPET_CONF_ENABLE);

    wb_printf("[ HPET  ] Free-running counter: %lu Hz\n", hpet_frequency_hz);
    return 0;
}

int init_hpet_periodic(void)
{
    uint64_t cap = hpet_read(HPET_GEN_CAP);
    uint32_t period_fs = cap >> 32;
    uint64_t timer_conf = hpet_read(TIMER0_CONF_CAP);
    if (!period_fs || !hpet_frequency_hz ||
        !(timer_conf & HPET_TN_PER_INT_CAP))
        return -1;
    uint64_t period_ticks = (hpet_frequency_hz + HPET_FALLBACK_HZ / 2) / HPET_FALLBACK_HZ;
    if (!period_ticks)
        return -1;
    uint64_t global_conf = hpet_read(HPET_GEN_CONF) &
                           ~(HPET_CONF_ENABLE | HPET_CONF_LEG_RT);
    hpet_write(HPET_GEN_CONF, global_conf);
    timer_conf &= ~(HPET_TN_INT_ENABLE | HPET_TN_PERIODIC | HPET_TN_SET_ACCUM |
                    HPET_TN_32BIT | HPET_TN_INT_ROUTE_MASK | HPET_TN_FSB_ENABLE |
                    HPET_TN_TYPE_LEVEL);
    timer_conf |= HPET_TN_INT_ENABLE | HPET_TN_PERIODIC | HPET_TN_SET_ACCUM |
                  (2ULL << HPET_TN_INT_ROUTE_SHIFT);
    hpet_write(TIMER0_CONF_CAP, timer_conf);
    hpet_write(TIMER0_COMPARATOR, period_ticks);
    hpet_write(HPET_GEN_CONF, global_conf | HPET_CONF_ENABLE);
    return 0;
}

void hpet_udelay(uint64_t us)
{
    uint64_t start = hpet_read(HPET_MAIN_COUNTER);
    uint64_t delta = (us * hpet_frequency_hz) / 1000000ULL;

    while (hpet_elapsed(start, hpet_read(HPET_MAIN_COUNTER)) < delta)
        __asm__ __volatile__("pause");
}
