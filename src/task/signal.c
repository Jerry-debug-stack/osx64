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

/* The visible frame documents what was interrupted.  The authoritative
 * context remains in the PCB, so a forged sigreturn cannot raise privilege. */
typedef struct user_signal_frame {
    uint64_t magic;
    uint64_t signum;
    registers_t interrupted;
} user_signal_frame_t;

static bool supported_signal(int signum)
{
    return signum == SIGINT || signum == SIGTERM || signum == SIGKILL;
}

static bool user_code_pointer(uintptr_t address)
{
    return address > 1 && address < USER_ELF_END;
}

uintptr_t sys_signal_action(int signum, uintptr_t handler, uintptr_t restorer)
{
    pcb_t *task = get_current();
    if (task->is_ker || (signum != SIGINT && signum != SIGTERM) ||
        (handler > 1 && !user_code_pointer(handler)) ||
        !user_code_pointer(restorer))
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

bool signal_pending_unblocked(pcb_t *task)
{
    uint32_t pending = __atomic_load_n(&task->sig_pending, __ATOMIC_ACQUIRE);
    uint32_t blocked = __atomic_load_n(&task->sig_blocked, __ATOMIC_ACQUIRE);
    return (pending & ((1U << SIGKILL) | ~blocked)) != 0;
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
    list_for_each(item, &task_manager.all_list.list) {
        pcb_t *task = container_of(item, pcb_t, all_list);
        wait_queue_t *wq = task->interrupt_wait_queue;
        if (!wq || !signal_pending_unblocked(task)) continue;
        if (!spin_trylock(&wq->lock)) { retry = true; continue; }
        if (task->state == TASK_STATE_SLEEP_INTERRUPTABLE &&
            !try_put_to_ready_list_first_irq(task))
            retry = true;
        spin_unlock(&wq->lock);
    }
    spin_unlock(&task_manager.all_list.lock);
    if (retry)
        __atomic_store_n(&signal_wake_requested, 1, __ATOMIC_RELEASE);
}

int sys_kill(int pid, int signum)
{
    if (!supported_signal(signum) || pid == 0 || pid == INT32_MIN)
        return OS_ERR_INVALID;
    int found = 0;
    spin_lock(&task_manager.all_list.lock);
    list_head_t *item;
    list_for_each(item, &task_manager.all_list.list) {
        pcb_t *target = container_of(item, pcb_t, all_list);
        if (target->is_ker || target->exit_complete ||
            (pid > 0 ? target->pid != pid :
             __atomic_load_n(&target->pgid, __ATOMIC_ACQUIRE) != -pid))
            continue;
        queue_signal(target, signum);
        found = 1;
        if (pid > 0) break;
    }
    spin_unlock(&task_manager.all_list.lock);
    return found ? 0 : OS_ERR_NOT_FOUND;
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

int sys_setpgid(int pid, int pgid)
{
    pcb_t *current = get_current();
    if (current->is_ker || pid < 0 || pgid < 0)
        return OS_ERR_INVALID;
    if (!pid) pid = current->pid;
    if (!pgid) pgid = pid;
    if (pid == current->pid) {
        __atomic_store_n(&current->pgid, pgid, __ATOMIC_RELEASE);
        return 0;
    }
    spin_lock(&current->childs.lock);
    list_head_t *item;
    list_for_each(item, &current->childs.list) {
        pcb_t *child = container_of(item, pcb_t, child_list_item);
        if (child->pid == pid && !child->exit_complete) {
            __atomic_store_n(&child->pgid, pgid, __ATOMIC_RELEASE);
            spin_unlock(&current->childs.lock);
            return 0;
        }
    }
    spin_unlock(&current->childs.lock);
    return OS_ERR_NO_CHILD;
}

static void save_signal_fpu(pcb_t *task, signal_context_t *context)
{
    context->used_fpu = task->fpu.used_fpu;
    if (!context->used_fpu) return;
    if (task->fpu.fpu_dirty) {
        __asm__ __volatile__("fxsave %0" : "=m" (context->fpu_save_area)
                             : : "memory");
    } else {
        memcpy(context->fpu_save_area, task->fpu.fpu_save_area,
               sizeof(context->fpu_save_area));
    }
}

void signal_dispatch_on_return(registers_t *regs)
{
    if ((regs->cs & 3) != 3) return;
    pcb_t *task = get_current();
    if (task->is_ker) return;
    uint32_t pending = __atomic_load_n(&task->sig_pending, __ATOMIC_ACQUIRE);
    uint32_t blocked = __atomic_load_n(&task->sig_blocked, __ATOMIC_ACQUIRE);
    uint32_t available = pending & ~blocked;
    if (pending & (1U << SIGKILL)) available |= 1U << SIGKILL;
    if (!available) return;
    int signum = (available & (1U << SIGKILL)) ? SIGKILL :
                 (available & (1U << SIGINT)) ? SIGINT : SIGTERM;
    __atomic_fetch_and(&task->sig_pending, ~(1U << signum), __ATOMIC_ACQ_REL);
    uintptr_t handler = (uintptr_t)task->sig_handlers[signum];
    if (signum == SIGKILL || handler == (uintptr_t)SIG_DFL)
        sys_exit_signal(signum);
    if (handler == (uintptr_t)SIG_IGN) return;
    if (task->signal_depth == SIGNAL_NEST_MAX || !task->sig_restorer)
        sys_exit_signal(signum);

    /* The interrupted function may use the 128-byte SysV red zone.  The
     * frame is above the new handler's return address, away from its stack. */
    if (regs->rsp < USER_HEAP_START + 128 + sizeof(user_signal_frame_t) + 24 ||
        regs->rsp > USER_STACK_TOP)
        sys_exit_signal(signum);
    uint64_t frame_address =
        (regs->rsp - 128 - sizeof(user_signal_frame_t)) & ~15ULL;
    uint64_t call_rsp = frame_address - 8;
    if (!user_buffer_accessible(task->cr3, (void *)call_rsp,
                                sizeof(user_signal_frame_t) + 8, true))
        sys_exit_signal(signum);

    signal_context_t *context = &task->signal_contexts[task->signal_depth++];
    context->regs = *regs;
    context->old_blocked = blocked;
    context->user_frame = frame_address;
    save_signal_fpu(task, context);
    __atomic_store_n(&task->sig_blocked, blocked | (1U << signum),
                     __ATOMIC_RELEASE);
    user_signal_frame_t user_frame = {
        .magic = SIGNAL_FRAME_MAGIC,
        .signum = (uint64_t)signum,
        .interrupted = *regs,
    };
    *(uint64_t *)call_rsp = task->sig_restorer;
    *(user_signal_frame_t *)frame_address = user_frame;
    regs->rip = handler;
    regs->rsp = call_rsp;
    regs->rdi = (uint64_t)signum;
}

int sys_signal_return(registers_t *regs)
{
    pcb_t *task = get_current();
    if (!task->signal_depth) return -1;
    signal_context_t *context = &task->signal_contexts[task->signal_depth - 1];
    if (regs->rsp != context->user_frame ||
        !user_buffer_accessible(task->cr3, (void *)context->user_frame,
                                sizeof(user_signal_frame_t), false))
        return -1;
    user_signal_frame_t *frame = (void *)context->user_frame;
    if (frame->magic != SIGNAL_FRAME_MAGIC) return -1;
    *regs = context->regs;
    __atomic_store_n(&task->sig_blocked, context->old_blocked,
                     __ATOMIC_RELEASE);
    if (context->used_fpu) {
        memcpy(task->fpu.fpu_save_area, context->fpu_save_area,
               sizeof(context->fpu_save_area));
        task->fpu.used_fpu = true;
    } else {
        task->fpu.used_fpu = false;
    }
    task->fpu.fpu_dirty = false;
    uint64_t cr0 = read_cr0();
    write_cr0(cr0 | CR0_TS);
    task->signal_depth--;
    return 0;
}
