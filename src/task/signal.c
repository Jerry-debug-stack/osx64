#include "task.h"
#include "const.h"
#include "uconst.h"
#include "mm/mm.h"
#include "lib/string.h"
#include "machine/cpu.h"
#include "protect.h"
#include "lib/io.h"

extern task_manager_t task_manager;
static uint32_t signal_wake_requested;

#define SIGNAL_FRAME_MAGIC 0x5349474e414c4652ULL

/* The user frame is the authoritative interrupted context.  sigreturn
 * validates it and sanitizes privileged state before restoring; longjmp can
 * abandon a frame without leaving kernel-side signal state behind. */
typedef struct user_signal_frame {
    uint64_t magic;
    uint64_t signum;
    uint64_t old_blocked;
    uint64_t used_fpu;
    uint8_t fpu_save_area[512] __attribute__((aligned(16)));
    registers_t interrupted;
} user_signal_frame_t;
_Static_assert(offsetof(user_signal_frame_t, fpu_save_area) == 32, "signal FPU state offset");
_Static_assert(sizeof(user_signal_frame_t) == 720, "signal frame layout");

static bool job_control_signal(int signum)
{
    return signum == SIGSTOP || signum == SIGTSTP || signum == SIGCONT || signum == SIGTTIN ||
           signum == SIGTTOU;
}

static bool supported_signal(int signum)
{
    return signum > 0 && signum < 32 && !job_control_signal(signum);
}

static bool catchable_signal(int signum)
{
    return supported_signal(signum) && signum != SIGKILL;
}

static bool default_ignored_signal(int signum)
{
    return signum == SIGCHLD || signum == SIGURG || signum == SIGWINCH;
}

static bool user_code_pointer(uintptr_t address)
{
    return address > 1 && address < USER_ELF_END;
}

uintptr_t sys_signal_action(int signum, uintptr_t handler, uintptr_t restorer)
{
    pcb_t *task = get_current();
    if (task->is_kernel_thread || !catchable_signal(signum))
        return (uintptr_t)SIG_ERR;
    /* A zero handler and restorer request the current disposition without
     * changing it. signal() always supplies its user trampoline. */
    if (!restorer && !handler)
        return (uintptr_t)task->sig_handlers[signum];
    if ((handler > 1 && !user_code_pointer(handler)) || !user_code_pointer(restorer))
        return (uintptr_t)SIG_ERR;
    uintptr_t previous = (uintptr_t)task->sig_handlers[signum];
    task->sig_handlers[signum] = (signal_handler_t)handler;
    task->sig_restorer = restorer;
    return previous;
}

static void queue_signal(pcb_t *task, int signum)
{
    __atomic_fetch_or(&task->sig_pending, 1U << signum, __ATOMIC_RELEASE);
    __atomic_store_n(&signal_wake_requested, 1, __ATOMIC_RELEASE);
}

void signal_queue(pcb_t *task, int signum)
{
    if (!task || task->is_kernel_thread || task->exit_complete || !supported_signal(signum))
        return;
    queue_signal(task, signum);
}

bool signal_pending_unblocked(pcb_t *task)
{
    uint32_t pending = __atomic_load_n(&task->sig_pending, __ATOMIC_ACQUIRE);
    uint32_t blocked = __atomic_load_n(&task->sig_blocked, __ATOMIC_ACQUIRE);
    uint32_t available = pending & ~blocked;
    if (available & (1U << SIGKILL))
        return true;
    for (int signum = 1; signum < 32; signum++) {
        if (!(available & (1U << signum)))
            continue;
        uintptr_t handler = (uintptr_t)task->sig_handlers[signum];
        if (handler == (uintptr_t)SIG_IGN)
            continue;
        if (handler == (uintptr_t)SIG_DFL && default_ignored_signal(signum))
            continue;
        return true;
    }
    return false;
}

/* Timer IRQ retries failed trylocks on the next tick.  The all-task lock
 * keeps a stack-allocated wait queue alive until its owner clears the link. */
void signal_wake_sleepers(void)
{
    if (!__atomic_exchange_n(&signal_wake_requested, 0, __ATOMIC_ACQ_REL))
        return;
    if (!spin_trylock(&task_manager.all_list.lock)) {
        __atomic_store_n(&signal_wake_requested, 1, __ATOMIC_RELEASE);
        return;
    }
    bool retry = false;
    list_head_t *item;
    list_for_each(item, &task_manager.all_list.list)
    {
        pcb_t *task = container_of(item, pcb_t, all_list);
        wait_queue_t *wq = task->interrupt_wait_queue;
        if (!wq || !signal_pending_unblocked(task))
            continue;
        if (!spin_trylock(&wq->lock)) {
            retry = true;
            continue;
        }
        bool woke = false;
        if (task->state == TASK_STATE_SLEEP_INTERRUPTABLE) {
            if (!try_put_to_ready_list_first_irq(task))
                retry = true;
            else
                woke = true;
        }
        spin_unlock(&wq->lock);
        if (woke)
            task_wakeup_notify(task->cpu_id, false);
    }
    spin_unlock(&task_manager.all_list.lock);
    if (retry)
        __atomic_store_n(&signal_wake_requested, 1, __ATOMIC_RELEASE);
}

int sys_kill(int pid, int signum)
{
    if (signum < 0 || signum >= 32 || (signum && !supported_signal(signum)) || pid == INT32_MIN)
        return OS_ERR_INVALID;
    int pgid = pid == 0 ? get_current()->pgid : (pid < 0 ? -pid : 0);
    int found = 0;
    spin_lock(&task_manager.all_list.lock);
    list_head_t *item;
    list_for_each(item, &task_manager.all_list.list)
    {
        pcb_t *target = container_of(item, pcb_t, all_list);
        if (target->is_kernel_thread || target->exit_complete ||
            (pid > 0 ? target->pid != pid
                     : __atomic_load_n(&target->pgid, __ATOMIC_ACQUIRE) != pgid))
            continue;
        if (signum)
            queue_signal(target, signum);
        found = 1;
        if (pid > 0)
            break;
    }
    spin_unlock(&task_manager.all_list.lock);
    return found ? 0 : OS_ERR_NOT_FOUND;
}

int sys_sigprocmask(int how, uint32_t set, uint32_t *oldset)
{
    pcb_t *task = get_current();
    if (task->is_kernel_thread)
        return OS_ERR_INVALID;
    if (oldset && !user_buffer_accessible(task->cr3, oldset, sizeof(*oldset), true))
        return OS_ERR_BAD_ADDRESS;

    uint32_t old = __atomic_load_n(&task->sig_blocked, __ATOMIC_ACQUIRE);
    if (how != -1) {
        uint32_t updated;
        switch (how) {
            case SIG_BLOCK:
                updated = old | set;
                break;
            case SIG_UNBLOCK:
                updated = old & ~set;
                break;
            case SIG_SETMASK:
                updated = set;
                break;
            default:
                return OS_ERR_INVALID;
        }
        /* SIGKILL and SIGSTOP cannot be blocked. */
        updated &= ~((1U << SIGKILL) | (1U << SIGSTOP));
        __atomic_store_n(&task->sig_blocked, updated, __ATOMIC_RELEASE);
    }

    if (oldset && copy_to_user(oldset, &old, sizeof(old)) != 0)
        return OS_ERR_BAD_ADDRESS;
    return 0;
}

int sys_getpid(void)
{
    return get_current()->pid;
}

int sys_getppid(void)
{
    /* Reparenting and parent reclamation are serialized by parent_lock. */
    spin_lock(&task_manager.parent_lock);
    pcb_t *parent = get_current()->parent;
    int pid = parent ? parent->pid : 0;
    spin_unlock(&task_manager.parent_lock);
    return pid;
}

int sys_getpgrp(void)
{
    return __atomic_load_n(&get_current()->pgid, __ATOMIC_ACQUIRE);
}

int sys_setsid(void)
{
    pcb_t *current = get_current();
    if (current->is_kernel_thread)
        return OS_ERR_INVALID;
    if (current->pid == current->pgid)
        return OS_ERR_NOT_PERMITTED;
    current->sid = current->pid;
    current->pgid = current->pid;
    return current->sid;
}

int sys_getsid(int pid)
{
    pcb_t *current = get_current();
    if (pid == 0)
        return current->sid;
    if (pid < 0)
        return OS_ERR_INVALID;
    int sid = OS_ERR_NO_PROCESS;
    spin_lock(&task_manager.all_list.lock);
    list_head_t *pos;
    list_for_each(pos, &task_manager.all_list.list)
    {
        pcb_t *task = container_of(pos, pcb_t, all_list);
        if (task->pid == pid) {
            sid = __atomic_load_n(&task->sid, __ATOMIC_ACQUIRE);
            break;
        }
    }
    spin_unlock(&task_manager.all_list.lock);
    return sid;
}

int sys_setpgid(int pid, int pgid)
{
    pcb_t *current = get_current();
    if (current->is_kernel_thread || pid < 0 || pgid < 0)
        return OS_ERR_INVALID;
    if (!pid)
        pid = current->pid;
    if (!pgid)
        pgid = pid;
    if (pid == current->pid) {
        __atomic_store_n(&current->pgid, pgid, __ATOMIC_RELEASE);
        return 0;
    }
    spin_lock(&current->children.lock);
    list_head_t *item;
    list_for_each(item, &current->children.list)
    {
        pcb_t *child = container_of(item, pcb_t, child_list_item);
        if (child->pid == pid && !child->exit_complete) {
            __atomic_store_n(&child->pgid, pgid, __ATOMIC_RELEASE);
            spin_unlock(&current->children.lock);
            return 0;
        }
    }
    spin_unlock(&current->children.lock);
    return OS_ERR_NO_CHILD;
}

static void save_signal_fpu(pcb_t *task, user_signal_frame_t *frame)
{
    frame->used_fpu = task->fpu.used_fpu;
    if (!frame->used_fpu)
        return;
    if (task->fpu.fpu_dirty) {
        __asm__ __volatile__("fxsave %0" : "=m"(frame->fpu_save_area) : : "memory");
    } else {
        memcpy(frame->fpu_save_area, task->fpu.fpu_save_area, sizeof(frame->fpu_save_area));
    }
}

static void signal_deliver(pcb_t *task, int signum, registers_t *regs, bool synchronous)
{
    uintptr_t handler = (uintptr_t)task->sig_handlers[signum];
    if (signum == SIGKILL)
        sys_exit_signal(signum);
    if (handler == (uintptr_t)SIG_DFL) {
        if (!synchronous && default_ignored_signal(signum))
            return;
        sys_exit_signal(signum);
    }
    if (handler == (uintptr_t)SIG_IGN) {
        /* A synchronous hardware fault cannot be ignored: returning would
         * repeat the same faulting instruction forever. */
        if (synchronous)
            sys_exit_signal(signum);
        return;
    }
    if (!task->sig_restorer)
        sys_exit_signal(signum);

    /* The interrupted function may use the 128-byte SysV red zone.  The
     * frame is above the new handler's return address, away from its stack. */
    if (regs->rsp < USER_HEAP_START + 128 + sizeof(user_signal_frame_t) + 24 ||
        regs->rsp > USER_STACK_TOP)
        sys_exit_signal(signum);
    uint64_t frame_address = (regs->rsp - 128 - sizeof(user_signal_frame_t)) & ~15ULL;
    uint64_t call_rsp = frame_address - 8;
    if (!user_buffer_accessible(task->cr3, (void *)call_rsp, sizeof(user_signal_frame_t) + 8, true))
        sys_exit_signal(signum);

    uint32_t blocked = __atomic_load_n(&task->sig_blocked, __ATOMIC_ACQUIRE);
    __atomic_store_n(&task->sig_blocked, blocked | (1U << signum), __ATOMIC_RELEASE);
    user_signal_frame_t user_frame = {
        .magic = SIGNAL_FRAME_MAGIC,
        .signum = (uint64_t)signum,
        .old_blocked = blocked,
        .interrupted = *regs,
    };
    save_signal_fpu(task, &user_frame);
    int copied =
        copy_to_user_nofault((void *)call_rsp, &task->sig_restorer, sizeof(task->sig_restorer));
    if (copied == 0)
        copied = copy_to_user_nofault((void *)frame_address, &user_frame, sizeof(user_frame));
    if (copied < 0) {
        __atomic_store_n(&task->sig_blocked, blocked, __ATOMIC_RELEASE);
        if (!synchronous && copied == OS_ERR_AGAIN) {
            __atomic_fetch_or(&task->sig_pending, 1U << signum, __ATOMIC_RELEASE);
            return;
        }
        sys_exit_signal(signum);
    }
    regs->rip = handler;
    regs->rsp = call_rsp;
    regs->rdi = (uint64_t)signum;
}

void signal_dispatch_on_return(registers_t *regs)
{
    if ((regs->cs & 3) != 3)
        return;
    pcb_t *task = get_current();
    if (task->is_kernel_thread)
        return;
    uint32_t pending = __atomic_load_n(&task->sig_pending, __ATOMIC_ACQUIRE);
    uint32_t blocked = __atomic_load_n(&task->sig_blocked, __ATOMIC_ACQUIRE);
    uint32_t available = pending & ~blocked;
    if (pending & (1U << SIGKILL))
        available |= 1U << SIGKILL;
    if (!available)
        return;
    int signum = -1;
    if (available & (1U << SIGKILL)) {
        signum = SIGKILL;
    } else {
        for (int i = 1; i < 32; i++) {
            if (available & (1U << i)) {
                signum = i;
                break;
            }
        }
    }
    if (signum < 0)
        return;
    __atomic_fetch_and(&task->sig_pending, ~(1U << signum), __ATOMIC_ACQ_REL);
    signal_deliver(task, signum, regs, false);
}

void signal_dispatch_synchronous(registers_t *regs, int signum)
{
    pcb_t *task = get_current();
    if (task->is_kernel_thread || (regs->cs & 3) != 3 || !catchable_signal(signum))
        return;
    signal_deliver(task, signum, regs, true);
}

int sys_signal_return(registers_t *regs)
{
    pcb_t *task = get_current();
    if (task->is_kernel_thread)
        return -1;
    if (!user_buffer_accessible(task->cr3, (void *)regs->rsp, sizeof(user_signal_frame_t), false))
        return -1;
    user_signal_frame_t *user_frame = (void *)regs->rsp;
    if (user_frame->magic != SIGNAL_FRAME_MAGIC || user_frame->signum == 0 ||
        user_frame->signum >= 32)
        return -1;

    user_signal_frame_t frame = *user_frame;
    if ((frame.interrupted.cs & 3) != 3 || (frame.interrupted.ss & 3) != 3)
        return -1;
    /* The user frame is now authoritative, so sanitize the privilege-sensitive
     * flags a forged or modified frame could otherwise restore. */
    frame.interrupted.rflags &= ~((3ULL << 12) | (1ULL << 14) | (1ULL << 17));
    frame.old_blocked &= ~((1U << SIGKILL) | (1U << SIGSTOP));

    *regs = frame.interrupted;
    __atomic_store_n(&task->sig_blocked, (uint32_t)frame.old_blocked, __ATOMIC_RELEASE);
    if (frame.used_fpu) {
        memcpy(task->fpu.fpu_save_area, frame.fpu_save_area, sizeof(task->fpu.fpu_save_area));
        task->fpu.used_fpu = true;
    } else {
        task->fpu.used_fpu = false;
    }
    task->fpu.fpu_dirty = false;
    uint64_t cr0 = read_cr0();
    write_cr0(cr0 | CR0_TS);
    return 0;
}
