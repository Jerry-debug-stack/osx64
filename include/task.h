#ifndef OS_TASK_H
#define OS_TASK_H

#include <stdint.h>
#include <stdbool.h>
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

#define TASK_MAGIC 0x13973264       // for PCB safety
#define NR_OPEN_DEFAULT 64

typedef struct task_manager{
    spin_list_head_t all_list;
    spinlock_t id_lock;
    spinlock_t parent_lock;  // 保护 parent 指针及子进程链表的改挂
    uint64_t next_free_id;
} task_manager_t;

/* Saved by the assembly return paths, including the user iret frame. */
typedef struct registers {
    uint64_t    ds,es,r15,r14,r13,r12,r11,r10,r9,r8,
                rsi,rdi,rbp,rdx,rcx,rbx,rax,
                rip,cs,rflags,rsp,ss;
} registers_t;

/* Stack layout produced by irq_err_save plus the exception stub. */
typedef struct exception_frame {
    uint64_t    ds,es,r15,r14,r13,r12,r11,r10,r9,r8,
                rsi,rdi,rbp,rdx,rcx,rbx,rax,
                interrupt_num,error_no,
                rip,cs,rflags,rsp,ss;
} exception_frame_t;

enum task_state{
    TASK_STATE_READY,
    TASK_STATE_RUNNING,
    TASK_STATE_SLEEP_INTERRUPTABLE,
    TASK_STATE_SLEEP_NOT_INTR_ABLE,
    TASK_EXITING,
    TASK_ZOMBIE,
    TASK_DEAD
};

typedef struct wait_ctx {
    timer_t timer;              /* TIMER_WAIT */
    list_head_t expired_item;
    wait_queue_t *wq;
    uint32_t refs;
    volatile uint8_t timed_out;
    volatile uint8_t timer_done;
} wait_ctx_t;

typedef struct pcb
{
    /* 直接通过与运算就可以解决问题 */
    uint64_t rsp;
    /* basic information */
    char *name;
    int pid;
    bool is_ker;
    /* Number of script interpreters traversed by the current exec chain. */
    uint8_t exec_shebang_depth;
    uint64_t cr3;
    uint64_t user_brk;
    timer_t sched_timer;
    uint64_t slice_remaining_ns;
    bool sched_timer_queued;
    uint32_t cpuid;
    list_head_t all_list;
    /* parent relationship */
    struct pcb *parent;
    spin_list_head_t childs;
    /* scheduler needed */
    list_head_t ready_list_item;
    list_head_t other_list_item;
    list_head_t child_list_item;
    list_head_t wait_list_item;
    wait_queue_t wait_queue;
    wait_ctx_t io_wait;
    posix_timer_t posix_timers[POSIX_TIMER_MAX];
    posix_timer_t real_timer;
    uint32_t preempt_num;
    uint64_t io_wakeup_stamp;
    uint8_t io_wakeup_sampled;
    /* 定时器 */
    spin_list_head_t timers;
    uint32_t signal;
    bool terminate_requested;
    /* Signal actions and pending bits are independent of the timer signal
     * field above, which is an older kernel-internal event mask. */
    uint32_t sig_pending;
    uint32_t sig_blocked;
    signal_handler_t sig_handlers[32];
    uintptr_t sig_restorer;
    int pgid;
    int sid;
    /* Raw HPET CPU accounting; converted to nanoseconds only at read time. */
    uint64_t cpu_hpet_ticks;
    uint64_t child_cpu_hpet_ticks;
    uint64_t child_sys_hpet_ticks;
    uint64_t run_start_hpet;
    uint64_t sys_hpet_ticks;
    uint64_t syscall_run_start_hpet;
    bool in_syscall;
    wait_queue_t *interrupt_wait_queue;
    /* 文件系统 */
    fd_entry_t fds[NR_OPEN_DEFAULT];
    struct dentry *cwd;
    struct dentry *root;
    uint64_t user_gs_base;
    uint64_t user_fs_base;
    struct pty_pair *tty_restore_pair;
    termios_t tty_restore_settings;
    uint64_t tty_restore_version;
    /* A failed tcp_connect has no fd on which to query its ICMP detail. */
    net_icmp_error_t last_connect_error;
    uint8_t last_connect_error_valid;
    
    enum task_state state;
    int exit_status;
    uint8_t termination_signal; /* Zero for exit(), signal number otherwise. */
    /* Published under parent's childs.lock; waitpid never reads state. */
    bool exit_complete;
    
    struct {
        bool used_fpu;
        uint8_t fpu_save_area[512] __attribute__((aligned(16)));
        bool fpu_dirty;
    } fpu;
    
    uint32_t magic;
} pcb_t;

/// @brief 保存上下文信息
/// @brief task启动时的栈（或者是schedule时的栈）
typedef struct task_start {
    uint64_t rbx,rbp,r12,r13,r14,r15,ret;
} task_start_t;

extern pcb_t *pcb_of_init;

pcb_t *get_current(void);
void put_to_ready_list_first(pcb_t *task);
void put_to_ready_list_first_io(pcb_t *task);
void task_wakeup_notify(uint32_t cpu_id, bool io_completion);
void irq_exit_resched(void);
/* Caller holds the task's wait-queue lock. Never spins on a ready-list lock. */
bool try_put_to_ready_list_first_irq(pcb_t *task);

int kernel_thread_default(char *name, void *addr,void *arg);
int kernel_thread_link_init(char *name, void *addr,void *arg);
int kernel_thread_link_init_on_cpu(char *name, void *addr, void *arg,
                                   uint32_t cpu);

int sys_waitpid(int pid, int *status);
/* Returns 0 while a matching child still runs, -1 if none exists. */
int sys_waitpid_nonblock(int pid, int *status);
int sys_waitpid_posix(int pid, int *status, int options);
int sys_terminate_child(int pid);
void task_check_termination(void);
uintptr_t sys_signal_action(int signum, uintptr_t handler, uintptr_t restorer);
int sys_kill(int pid, int signum);
int sys_getpid(void);
int sys_get_cpu_time(uint64_t *self_user_ns, uint64_t *self_sys_ns,
                     uint64_t *child_user_ns, uint64_t *child_sys_ns);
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

int sys_execv(const char* path, char* const argv[]);
int sys_execve(const char* path, char* const argv[], char* const envp[]);

#endif
