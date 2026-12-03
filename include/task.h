#ifndef OS_TASK_H
#define OS_TASK_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "lib/my_list.h"
#include "lib/safelist.h"
#include "lib/timer_types.h"
#include "lib/wait_queue.h"
#include "uterminal.h"
#include "unet.h"
#include "usignal.h"
#include "fs/fs.h"
#include "os_timer.h"

struct pty_pair;
struct vm_region;

#define TASK_MAGIC 0x13973264 /* Detect corrupted task descriptors. */
#define NR_OPEN_DEFAULT 64

typedef struct task_manager {
    spin_list_head_t all_list;
    spinlock_t id_lock;
    uint64_t next_free_id;
    spinlock_t parent_lock; /* Protects parent pointers and child-list reparenting. */
} task_manager_t;

/* Saved by the assembly return paths, including the user iret frame. */
typedef struct registers {
    uint64_t ds;
    uint64_t es;
    uint64_t r15;
    uint64_t r14;
    uint64_t r13;
    uint64_t r12;
    uint64_t r11;
    uint64_t r10;
    uint64_t r9;
    uint64_t r8;
    uint64_t rsi;
    uint64_t rdi;
    uint64_t rbp;
    uint64_t rdx;
    uint64_t rcx;
    uint64_t rbx;
    uint64_t rax;
    uint64_t rip;
    uint64_t cs;
    uint64_t rflags;
    uint64_t rsp;
    uint64_t ss;
} registers_t;
_Static_assert(sizeof(registers_t) == 176, "assembly register frame layout");
_Static_assert(offsetof(registers_t, rip) == 136, "assembly iret frame offset");

/* Stack layout produced by irq_err_save plus the exception stub. */
typedef struct exception_frame {
    uint64_t ds;
    uint64_t es;
    uint64_t r15;
    uint64_t r14;
    uint64_t r13;
    uint64_t r12;
    uint64_t r11;
    uint64_t r10;
    uint64_t r9;
    uint64_t r8;
    uint64_t rsi;
    uint64_t rdi;
    uint64_t rbp;
    uint64_t rdx;
    uint64_t rcx;
    uint64_t rbx;
    uint64_t rax;
    uint64_t interrupt_num;
    uint64_t error_no;
    uint64_t rip;
    uint64_t cs;
    uint64_t rflags;
    uint64_t rsp;
    uint64_t ss;
} exception_frame_t;
_Static_assert(sizeof(exception_frame_t) == 192, "assembly exception frame layout");
_Static_assert(offsetof(exception_frame_t, interrupt_num) == 136,
               "assembly exception number offset");

enum task_state {
    TASK_STATE_READY,
    TASK_STATE_RUNNING,
    TASK_STATE_SLEEP_INTERRUPTABLE,
    TASK_STATE_SLEEP_NOT_INTR_ABLE,
    TASK_EXITING,
    TASK_ZOMBIE,
    TASK_DEAD
};

typedef struct wait_ctx {
    timer_t timer; /* TIMER_WAIT */
    list_head_t expired_item;
    wait_queue_t *wait_queue;
    uint32_t refs;
    volatile uint8_t timed_out;
    volatile uint8_t timer_done;
} wait_ctx_t;

typedef struct pcb {
    /* task_switch_unlock saves and loads rsp at offset zero. */
    uint64_t rsp;

    /* Identity and exit state. */
    char *name;
    int pid;
    bool is_kernel_thread;
    enum task_state state;
    int exit_status;
    uint8_t termination_signal; /* Zero for exit(), signal number otherwise. */
    /* Published under the parent's children.lock; waitpid never reads state. */
    bool exit_complete;

    /* Parent and task-list membership. */
    struct pcb *parent;
    spin_list_head_t children;
    list_head_t child_list_item;
    list_head_t all_list;

    /* Scheduling and run-queue state. */
    uint32_t cpu_id;
    list_head_t ready_list_item;
    list_head_t other_list_item;
    uint32_t preempt_num;
    timer_t sched_timer;
    uint64_t slice_remaining_ns;
    bool sched_timer_queued;

    /* Sleep, wake-up and timers. */
    list_head_t wait_list_item;
    wait_queue_t wait_queue;
    wait_ctx_t io_wait;
    wait_queue_t *interrupt_wait_queue;
    spin_list_head_t timers;
    posix_timer_t posix_timers[POSIX_TIMER_MAX];
    posix_timer_t real_timer;
    uint64_t io_wakeup_stamp;
    uint8_t io_wakeup_sampled;
    /* Legacy kernel-internal timer event mask, distinct from POSIX signals. */
    uint32_t signal;

    /* CPU accounting uses raw HPET ticks until queried. */
    uint64_t cpu_hpet_ticks;
    uint64_t child_cpu_hpet_ticks;
    uint64_t child_sys_hpet_ticks;
    uint64_t run_start_hpet;
    uint64_t sys_hpet_ticks;
    uint64_t syscall_run_start_hpet;
    bool in_syscall;

    /* Address space and user thread-local storage. */
    uint64_t cr3;
    uint64_t user_brk;
    struct vm_region *vm_regions;
    uint64_t user_gs_base;
    uint64_t user_fs_base;

    /* Signals and process group. */
    bool terminate_requested;
    uint32_t sig_pending;
    uint32_t sig_blocked;
    signal_handler_t sig_handlers[32];
    uintptr_t sig_restorer;
    int pgid;
    int sid;

    /* File descriptors and working directories. */
    fd_entry_t fds[NR_OPEN_DEFAULT];
    struct dentry *cwd;
    struct dentry *root;

    /* Terminal state restored after process exit. */
    struct pty_pair *tty_restore_pair;
    termios_t tty_restore_settings;
    uint64_t tty_restore_version;

    /* A failed tcp_connect has no fd on which to query its ICMP detail. */
    net_icmp_error_t last_connect_error;
    uint8_t last_connect_error_valid;

    struct {
        bool used_fpu;
        uint8_t fpu_save_area[512] __attribute__((aligned(16)));
        bool fpu_dirty;
    } fpu;

    uint32_t magic;
} pcb_t;

_Static_assert(offsetof(pcb_t, rsp) == 0, "task switch requires rsp at offset zero");
_Static_assert(offsetof(pcb_t, fpu.fpu_save_area) % 16 == 0,
               "FPU save area must remain 16-byte aligned");
_Static_assert(sizeof(pcb_t) <= 4816, "PCB must not consume more kernel stack than before");

/* Saved register subset at the bottom of a newly scheduled kernel stack. */
typedef struct task_start {
    uint64_t rbx;
    uint64_t rbp;
    uint64_t r12;
    uint64_t r13;
    uint64_t r14;
    uint64_t r15;
    uint64_t ret;
} task_start_t;
_Static_assert(sizeof(task_start_t) == 56, "assembly task-start frame layout");

extern pcb_t *init_pcb;

pcb_t *get_current(void);
void init_cwd_for_started_tasks(struct dentry *root);
void put_to_ready_list_first(pcb_t *task);
void put_to_ready_list_first_io(pcb_t *task);
void task_wakeup_notify(uint32_t cpu_id, bool io_completion);
void irq_exit_resched(void);
/* Caller holds the task's wait-queue lock. Never spins on a ready-list lock. */
bool try_put_to_ready_list_first_irq(pcb_t *task);

int kernel_thread_default(char *name, void *addr, void *arg);
int kernel_thread_link_init(char *name, void *addr, void *arg);
int kernel_thread_link_init_on_cpu(char *name, void *addr, void *arg, uint32_t cpu);

int sys_waitpid(int pid, int *status);
/* Returns 0 while a matching child still runs, -1 if none exists. */
int sys_waitpid_nonblock(int pid, int *status);
int sys_waitpid_posix(int pid, int *status, int options);
int sys_terminate_child(int pid);
void task_check_termination(void);
uintptr_t sys_signal_action(int signum, uintptr_t handler, uintptr_t restorer);
int sys_kill(int pid, int signum);
int sys_getpid(void);
int sys_get_cpu_time(uint64_t *self_user_ns, uint64_t *self_sys_ns, uint64_t *child_user_ns,
                     uint64_t *child_sys_ns);
void syscall_account_enter(void);
void syscall_account_exit(void);
int sys_getpgrp(void);
int sys_setpgid(int pid, int pgid);
int sys_setsid(void);
int sys_getsid(int pid);
void signal_dispatch_on_return(registers_t *regs);
int sys_signal_return(registers_t *regs);
bool signal_pending_unblocked(pcb_t *task);
void signal_wake_sleepers(void);
void signal_queue(pcb_t *task, int signum);
void signal_dispatch_synchronous(registers_t *regs, int signum);
_Noreturn void sys_exit(int exit_status);
_Noreturn void sys_exit_signal(int signum);

void schedule(void);
/* Called by task_switch_unlock after switching to the next kernel stack. */
void task_switch_complete_exit(pcb_t *old);
void __schedule_locked(uint8_t intr);
void __schedule_other_locked(spinlock_t *wq_lock);
void sys_yield(void);

int sys_execv(const char *path, char *const argv[]);
int sys_execve(const char *path, char *const argv[], char *const envp[]);

#endif
