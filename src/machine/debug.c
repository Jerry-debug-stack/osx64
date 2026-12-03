/*
 * Reserved debug core.
 *
 * The CPU selected by debug.core=N never receives scheduled tasks when the
 * feature is enabled.  Its idle context runs a pure polling loop on COM2 and
 * uses only a pool reserved from the kernel allocator at boot.  It
 * deliberately does not call wb_printf, kmalloc, mutex_lock, or blocking
 * spin_lock.  The feature is disabled by default and does not reserve a CPU
 * on machines that do not request it.
 */
#include <stdint.h>
#include <stddef.h>
#include "const.h"
#include "task.h"
#include "machine/cpu.h"
#include "machine/debug.h"
#include "mm/mm.h"
#include "lib/io.h"
#include "lib/timer.h"
#include "lib/string.h"
#include "view/view.h"

#define COM2_BASE 0x2f8
#define COM2_LSR (COM2_BASE + 5)
#define COM2_LSR_RX 0x01
#define COM2_LSR_TX 0x20

typedef struct debug_snapshot_task {
    int pid;
    int ppid;
    uint32_t cpuid;
    uint32_t state;
    uint32_t preempt_num;
    uint32_t exit_complete;
    uint32_t in_syscall;
    uint8_t ready_linked;
    uint8_t wait_linked;
    uint64_t rsp;
    uint64_t deadline_ns;
    char name[24];
} debug_snapshot_task_t;

typedef struct debug_snapshot_timer {
    uint32_t owner;
    uint32_t type;
    uint64_t deadline_ns;
    uint64_t period_ns;
    int pid;
} debug_snapshot_timer_t;

typedef struct debug_state {
    uint32_t used;
    uint32_t task_count;
    uint32_t timer_count;
    debug_snapshot_task_t tasks[DEBUG_MAX_TASKS];
    debug_snapshot_timer_t timers[DEBUG_MAX_TIMERS];
    char line[DEBUG_LINE_SIZE];
    uint32_t line_len;
} debug_state_t;

extern GLOBAL_CPU *cpus;
extern task_manager_t task_manager;

uint32_t debug_cpu_id = DEBUG_CPU_ID;
bool debug_core_enabled = false;

static uint8_t *debug_pool;
static debug_state_t *debug_state;

/* ---------------------------------------------------------------- COM2 */

static void com2_init(void)
{
    io_outbyte(COM2_BASE + 1, 0x00); /* no UART interrupts */
    io_outbyte(COM2_BASE + 3, 0x80); /* DLAB */
    io_outbyte(COM2_BASE + 0, 0x01); /* 115200 baud */
    io_outbyte(COM2_BASE + 1, 0x00);
    io_outbyte(COM2_BASE + 3, 0x03); /* 8n1 */
    io_outbyte(COM2_BASE + 2, 0x07); /* FIFO enable/clear */
    io_outbyte(COM2_BASE + 4, 0x03); /* DTR/RTS */
}

static void com2_putc(char c)
{
    for (uint32_t spin = 0; spin < 100000; spin++) {
        if (io_inbyte(COM2_LSR) & COM2_LSR_TX) {
            io_outbyte(COM2_BASE, (uint8_t)c);
            return;
        }
    }
}

static void com2_puts(const char *s)
{
    while (s && *s)
        com2_putc(*s++);
}

static int com2_getc(void)
{
    if (!(io_inbyte(COM2_LSR) & COM2_LSR_RX))
        return -1;
    return (int)(uint8_t)io_inbyte(COM2_BASE);
}

/* -------------------------------------------------------------- helpers */

static void put_u64(uint64_t value)
{
    char buf[21];
    int pos = 0;
    if (!value) {
        com2_putc('0');
        return;
    }
    while (value && pos < (int)sizeof(buf))
        buf[pos++] = (char)('0' + value % 10), value /= 10;
    while (pos)
        com2_putc(buf[--pos]);
}

static void put_i64(int64_t value)
{
    if (value < 0) {
        com2_putc('-');
        value = -value;
    }
    put_u64((uint64_t)value);
}

static void put_hex(uint64_t value)
{
    static const char hex[] = "0123456789abcdef";
    com2_puts("0x");
    for (int shift = 60; shift >= 0; shift -= 4) {
        unsigned digit = (unsigned)((value >> shift) & 0xf);
        if (shift != 60 && !(value >> shift))
            continue;
        com2_putc(hex[digit]);
    }
    if (!value)
        com2_putc('0');
}

static const char *state_name(uint32_t state)
{
    switch (state) {
        case TASK_STATE_RUNNING:
            return "RUN";
        case TASK_STATE_READY:
            return "READY";
        case TASK_STATE_SLEEP_INTERRUPTABLE:
            return "SLEEP_INT";
        case TASK_STATE_SLEEP_NOT_INTR_ABLE:
            return "SLEEP";
        case TASK_ZOMBIE:
            return "ZOMBIE";
        case TASK_EXITING:
            return "EXITING";
        default:
            return "?";
    }
}

static void copy_name(char *dst, size_t dst_size, const char *src)
{
    size_t i = 0;
    if (!dst_size)
        return;
    if (src) {
        while (src[i] && i + 1 < dst_size) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = 0;
}

/* -------------------------------------------------------------- commands */

static void dump_tasks(void)
{
    debug_state_t *st = debug_state;
    st->task_count = 0;
    if (!spin_trylock(&task_manager.all_list.lock)) {
        com2_puts("[dbg] tasks: all_list busy\r\n");
        return;
    }
    list_head_t *pos;
    list_for_each(pos, &task_manager.all_list.list)
    {
        if (st->task_count >= DEBUG_MAX_TASKS)
            break;
        pcb_t *task = container_of(pos, pcb_t, all_list);
        debug_snapshot_task_t *out = &st->tasks[st->task_count++];
        out->pid = task->pid;
        out->ppid = task->parent ? task->parent->pid : -1;
        out->cpuid = task->cpu_id;
        out->state = (uint32_t)task->state;
        out->preempt_num = __atomic_load_n(&task->preempt_num, __ATOMIC_RELAXED);
        out->exit_complete = task->exit_complete;
        out->in_syscall = task->in_syscall;
        out->ready_linked = task->ready_list_item.next != &task->ready_list_item;
        out->wait_linked = task->wait_list_item.next != &task->wait_list_item;
        out->rsp = task->rsp;
        out->deadline_ns = task->sched_timer.deadline_ns;
        copy_name(out->name, sizeof(out->name), task->name);
    }
    spin_unlock(&task_manager.all_list.lock);

    com2_puts("[dbg] tasks=");
    put_u64(st->task_count);
    com2_puts("  pid ppid cpu state preempt exit syscall rlink wlink rsp deadline name\r\n");
    for (uint32_t i = 0; i < st->task_count; i++) {
        debug_snapshot_task_t *t = &st->tasks[i];
        com2_puts("  ");
        put_u64((uint64_t)t->pid);
        com2_putc(' ');
        put_i64(t->ppid);
        com2_putc(' ');
        put_u64(t->cpuid);
        com2_putc(' ');
        com2_puts(state_name(t->state));
        com2_putc(' ');
        put_u64(t->preempt_num);
        com2_putc(' ');
        put_u64(t->exit_complete);
        com2_putc(' ');
        put_u64(t->in_syscall);
        com2_putc(' ');
        put_u64(t->ready_linked);
        com2_putc(' ');
        put_u64(t->wait_linked);
        com2_putc(' ');
        put_hex(t->rsp);
        com2_putc(' ');
        put_u64(t->deadline_ns / 1000000ULL);
        com2_putc(' ');
        com2_puts(t->name);
        com2_puts("\r\n");
    }
    for (uint32_t i = 0; i < st->task_count; i++) {
        debug_snapshot_task_t *t = &st->tasks[i];
        if (t->state == TASK_STATE_READY && !t->ready_linked) {
            com2_puts("[dbg] lost-ready pid=");
            put_i64(t->pid);
            com2_puts(" cpu=");
            put_u64(t->cpuid);
            com2_puts(" parent=");
            put_i64(t->ppid);
            com2_puts(" rsp=");
            put_hex(t->rsp);
            com2_puts(" deadline=");
            put_u64(t->deadline_ns / 1000000ULL);
            com2_puts(" name=");
            com2_puts(t->name);
            com2_puts("\r\n");
        }
    }
}

static void dump_cpus(void)
{
    for (uint32_t i = 0; i < cpus->total_num; i++) {
        CPU_ITEM *cpu = &cpus->items[i];
        int current_pid = 0;
        uint32_t current_state = 0, current_linked = 0;
        char current_name[24] = "?";
        bool has_current = false;
        uint32_t ready = 0;
        uint32_t ready_busy = 0;
        if (spin_trylock(&cpu->ready_list.lock)) {
            ready = cpu->total_ready_num;
            pcb_t *cur = cpu->now_running;
            if (cur) {
                has_current = true;
                current_pid = cur->pid;
                current_state = (uint32_t)cur->state;
                current_linked = cur->ready_list_item.next != &cur->ready_list_item;
                copy_name(current_name, sizeof(current_name), cur->name);
            }
            spin_unlock(&cpu->ready_list.lock);
        } else {
            ready_busy = 1;
        }
        com2_puts("[dbg] cpu=");
        put_u64(i);
        com2_puts(" debug=");
        put_u64(cpu->debug_core);
        com2_puts(" cur=");
        if (has_current) {
            put_u64((uint64_t)current_pid);
            com2_putc(':');
            com2_puts(current_name);
        } else {
            com2_puts(ready_busy ? "busy" : "none");
        }
        com2_puts(" state=");
        com2_puts(has_current ? state_name(current_state) : "?");
        com2_puts(" rlink=");
        put_u64(current_linked);
        com2_puts(" ready=");
        put_u64(ready);
        com2_puts(" rbusy=");
        put_u64(ready_busy);
        com2_puts(" rlock=");
        put_u64(cpu->ready_list.lock.lock);
        com2_puts(" pulls=");
        put_u64(cpu->load_pull_count);
        com2_puts(" timers_moved=");
        put_u64(cpu->timer_migrate_count);
        com2_puts(" lazy=");
        put_u64(cpu->lazy_rearm_count);
        com2_puts(" sched_stage=");
        put_u64(cpu->debug_sched_stage);
        com2_puts(" will=");
        put_i64(cpu->debug_will_pid);
        com2_putc('@');
        put_hex(cpu->debug_will_ptr);
        com2_puts("/");
        put_u64(cpu->debug_will_state);
        com2_puts(" need_yield=");
        put_u64(cpu->need_yield);
        com2_puts(" timer_irq=");
        put_u64(cpu->irq_timer_count);
        com2_puts("\r\n");
    }
}

static void dump_timers(void)
{
    debug_state_t *st = debug_state;
    st->timer_count = 0;
    for (uint32_t i = 0; i < cpus->total_num; i++) {
        CPU_ITEM *cpu = &cpus->items[i];
        if (!spin_trylock(&cpu->timer_list.lock)) {
            com2_puts("[dbg] timer list busy on cpu ");
            put_u64(i);
            com2_puts("\r\n");
            continue;
        }
        list_head_t *pos;
        list_for_each(pos, &cpu->timer_list.list)
        {
            if (st->timer_count >= DEBUG_MAX_TIMERS)
                break;
            timer_t *timer = container_of(pos, timer_t, list_item);
            debug_snapshot_timer_t *out = &st->timers[st->timer_count++];
            out->owner = timer->owner_cpu;
            out->type = (uint32_t)timer->timer_type;
            out->deadline_ns = timer->deadline_ns;
            out->period_ns = timer->period_ns;
            out->pid = timer->task ? timer->task->pid : -1;
        }
        spin_unlock(&cpu->timer_list.lock);
    }
    com2_puts("[dbg] timers=");
    put_u64(st->timer_count);
    com2_puts("\r\n");
    for (uint32_t i = 0; i < st->timer_count; i++) {
        debug_snapshot_timer_t *t = &st->timers[i];
        com2_puts("  cpu=");
        put_u64(t->owner);
        com2_puts(" type=");
        put_u64(t->type);
        com2_puts(" pid=");
        put_u64((uint64_t)t->pid);
        com2_puts(" deadline=");
        put_u64(t->deadline_ns / 1000000ULL);
        com2_puts("ms period=");
        put_u64(t->period_ns / 1000000ULL);
        com2_puts("ms\r\n");
    }
}

static void dump_ready(void)
{
    for (uint32_t i = 0; i < cpus->total_num; i++) {
        CPU_ITEM *cpu = &cpus->items[i];
        list_head_t *head = &cpu->ready_list.list;
        struct {
            int pid;
            uint32_t state;
            char name[24];
        } tasks[12];
        int count = 0;
        bool truncated = false;
        com2_puts("[dbg] ready cpu=");
        put_u64(i);
        if (!spin_trylock(&cpu->ready_list.lock)) {
            com2_puts(" busy\r\n");
            continue;
        }
        uintptr_t first = (uintptr_t)head->next;
        uintptr_t last = (uintptr_t)head->prev;
        uint32_t ready = cpu->total_ready_num;
        list_head_t *pos;
        list_for_each(pos, head)
        {
            if (count >= 12) {
                truncated = true;
                break;
            }
            pcb_t *task = container_of(pos, pcb_t, ready_list_item);
            tasks[count].pid = task->pid;
            tasks[count].state = (uint32_t)task->state;
            copy_name(tasks[count].name, sizeof(tasks[count].name), task->name);
            count++;
        }
        spin_unlock(&cpu->ready_list.lock);
        com2_puts(" head=");
        put_hex(first);
        com2_puts(" tail=");
        put_hex(last);
        com2_puts(" count=");
        put_u64(ready);
        com2_puts(" tasks=");
        for (int n = 0; n < count; n++) {
            com2_putc(' ');
            put_i64(tasks[n].pid);
            com2_putc(':');
            com2_puts(tasks[n].name);
            com2_putc('/');
            com2_puts(state_name(tasks[n].state));
        }
        if (truncated)
            com2_puts("...");
        com2_puts("\r\n");
    }
}

static void dump_pool(void)
{
    com2_puts("[dbg] pool base=");
    put_hex((uint64_t)(uintptr_t)debug_pool);
    com2_puts(" size=");
    put_u64(DEBUG_POOL_SIZE);
    com2_puts(" used=");
    put_u64(debug_state->used);
    com2_puts("\r\n");
}

static void dump_where(int pid)
{
    if (!spin_trylock(&task_manager.all_list.lock)) {
        com2_puts("[dbg] where: all_list busy\r\n");
        return;
    }
    pcb_t *found = NULL;
    list_head_t *pos;
    list_for_each(pos, &task_manager.all_list.list)
    {
        pcb_t *task = container_of(pos, pcb_t, all_list);
        if (task->pid == pid) {
            found = task;
            break;
        }
    }
    if (!found) {
        spin_unlock(&task_manager.all_list.lock);
        com2_puts("[dbg] where: no such pid\r\n");
        return;
    }
    com2_puts("[dbg] pid=");
    put_u64((uint64_t)found->pid);
    com2_puts(" name=");
    com2_puts(found->name ? found->name : "?");
    com2_puts(" state=");
    com2_puts(state_name((uint32_t)found->state));
    com2_puts(" cpu=");
    put_u64(found->cpu_id);
    com2_puts(" rsp=");
    put_hex(found->rsp);
    com2_puts(" deadline=");
    put_u64(found->sched_timer.deadline_ns / 1000000ULL);
    com2_puts("ms in_syscall=");
    put_u64(found->in_syscall);
    com2_puts(" parent=");
    put_i64(found->parent ? found->parent->pid : -1);
    com2_puts(" exit=");
    put_u64(found->exit_complete);
    com2_puts(" rlink=");
    put_u64(found->ready_list_item.next != &found->ready_list_item);
    com2_puts(" wlink=");
    put_u64(found->wait_list_item.next != &found->wait_list_item);
    com2_puts(" iwq=");
    put_hex((uint64_t)(uintptr_t)found->interrupt_wait_queue);
    com2_puts("\r\n");
    spin_unlock(&task_manager.all_list.lock);
}

static void dump_help(void)
{
    com2_puts("[dbg] commands: help tasks cpus timers ready pool where <pid>\r\n");
}

static void execute_line(char *line)
{
    while (*line == ' ' || *line == '\t')
        line++;
    if (!*line)
        return;
    if (!__builtin_strcmp(line, "help")) {
        dump_help();
    } else if (!__builtin_strcmp(line, "tasks")) {
        dump_tasks();
    } else if (!__builtin_strcmp(line, "cpus")) {
        dump_cpus();
    } else if (!__builtin_strcmp(line, "timers")) {
        dump_timers();
    } else if (!__builtin_strcmp(line, "ready")) {
        dump_ready();
    } else if (!__builtin_strcmp(line, "pool")) {
        dump_pool();
    } else if (!__builtin_strncmp(line, "where ", 6)) {
        int pid = 0;
        const char *p = line + 6;
        while (*p >= '0' && *p <= '9')
            pid = pid * 10 + (*p++ - '0');
        dump_where(pid);
    } else {
        com2_puts("[dbg] unknown: ");
        com2_puts(line);
        com2_puts("\r\n");
    }
}

/* ------------------------------------------------------------- main loop */

static void debug_loop(void)
{
    debug_state_t *st = debug_state;
    com2_puts("\r\n[dbg] core ");
    put_u64(debug_cpu_id);
    com2_puts(" debugger ready; type help\r\n");
    for (;;) {
        int ch = com2_getc();
        if (ch >= 0) {
            if (ch == '\r' || ch == '\n') {
                com2_puts("\r\n");
                st->line[st->line_len] = 0;
                execute_line(st->line);
                st->line_len = 0;
            } else if (ch == 8 || ch == 127) {
                if (st->line_len) {
                    st->line_len--;
                    com2_puts("\b \b");
                }
            } else if (ch >= 32 && ch < 127 && st->line_len + 1 < sizeof(st->line)) {
                st->line[st->line_len++] = (char)ch;
                com2_putc((char)ch);
            }
        } else {
            __asm__ __volatile__("pause");
        }
    }
}

void debug_core_init(void)
{
    if (!debug_core_enabled) {
        wb_printf("[DEBUG ] debug core disabled\n");
        return;
    }
    if (debug_cpu_id == 0 || debug_cpu_id >= cpus->total_num) {
        wb_printf("[DEBUG ] debug.core=%u unavailable; debug core disabled\n", debug_cpu_id);
        debug_core_enabled = false;
        return;
    }
    debug_pool = kmalloc(DEBUG_POOL_SIZE);
    if (!debug_pool) {
        wb_printf("[DEBUG ] debug pool allocation failed\n");
        debug_core_enabled = false;
        return;
    }
    memset(debug_pool, 0, DEBUG_POOL_SIZE);
    debug_state = (debug_state_t *)debug_pool;
    debug_state->used = sizeof(debug_state_t);
    cpus->items[debug_cpu_id].debug_core = 1;
    com2_init();
    wb_printf("[DEBUG ] core %u reserved, pool=%#lx\n", debug_cpu_id,
              (unsigned long)(uintptr_t)debug_pool);
}

void debug_core_main(void)
{
    debug_loop();
}
