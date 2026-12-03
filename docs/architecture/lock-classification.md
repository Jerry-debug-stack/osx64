# Lock Classification and Audit

Status: current lock-classification reference.

## Two Spinlock Classes

### IRQ-safe: `spin_lock` / `spin_unlock`

The lock stores the caller's IF in its own `saved_flags`; the value is written
only after the lock is acquired and read before it is released, so remote
contenders cannot corrupt it.

```text
spin_lock:  flags = cli(); acquire; saved_flags = flags
spin_unlock: flags = saved_flags; release; restore flags
```

IRQ-safe locks do not change `preempt_num` and do not check `need_yield`.
They are used where a hard IRQ, timer IRQ, or scheduler handoff can reach the
same data.

### Preemption-only: `spin_lock_preempt` / `spin_unlock_preempt`

Interrupts stay enabled; this class increments `preempt_num`.  If a timer IRQ
arrives while the lock is held, the timer handler sets `CPU_ITEM.need_yield`
and does not schedule.  The outermost unlock does:

```text
release lock
intr = cli()
preempt_num--
if preempt_num == 0 and need_yield:
    need_yield = 0
    schedule()
restore intr
```

The `cli()` before clearing `need_yield` prevents a timer IRQ from setting the
flag again between the check and the schedule.

## Task Switch Handoff

IRQ-safe locks are not counted in `preempt_num`.  The task-switch assembly
therefore does not decrement any preempt count; it only releases the ready
and waiter locks after switching stacks.

The scheduler must enter the handoff with `preempt_num == 0`; a
preemption-only lock must never be held across a context switch.

Wait queue and mutex handoff callers restore IF from the lock's
`saved_flags` after the switch.  `mutex_lock` saves the entry IF itself and
restores it when it returns.

## IRQ-Reachable Locks (must use `spin_lock`)

| Lock | Path |
|---|---|
| `CPU_ITEM.ready_list.lock` | timer, scheduler, load balance |
| `CPU_ITEM.timer_list.lock` | timer insert, expiry, migration |
| `CPU_ITEM.sleep_lock` | timer sleeper wake, sleep insertion |
| `task_manager.all_list.lock` | `signal_wake_sleepers` from timer |
| `task_manager.parent_lock` | `task_switch_complete_exit` from scheduler |
| `pcb.children.lock` | same exit handoff |
| `pcb.wait_queue.lock` and all IRQ wait queues | timer/IRQ wake |
| `irq_event.wait.lock` | timer dispatch |
| `pcb.timers.lock` / CPU timer list coverage | task timer paths |
| `mm.lock`, slab, heap, page pool | `kfree` from timer dispatch |
| AHCI/UHCI/EHCI/xHCI/e1000e/keyboard | device IRQ handlers |
| network `state/udp/tcp/control` | network IRQ paths |
| `uart_tx_lock`, screen locks | IRQ/exception console output |
| PTY locks reached by keyboard/serial IRQ | tty input path |

Allocator locks are deliberately IRQ-safe directly; timer completion does not
defer `kfree`.

## Locks Allowed to Keep Interrupts Enabled

These are currently candidates for `spin_lock_preempt`, provided they are not
nested inside an IRQ-safe section that expects to schedule:

```text
task_manager.id_lock          (currently preempt-only)
cmos_lock                     (currently preempt-only)
ramfs node locks
VFS mount/inode/dentry locks
pipe lock
block manager device/block lists
mutex_t.queue_lock            (only if handoff rules are revalidated)
rwlock_t.lock                 (only if handoff rules are revalidated)
```

`mutex_t.queue_lock` and wait-queue locks are held during the scheduler
handoff.  They must remain IRQ-safe unless the handoff is redesigned.

`pipe` and VFS locks must not be downgraded if they are released while an
IRQ-safe lock is still held, because `spin_unlock_preempt` may schedule.

## Lock Order

```text
ready_list  -> timer_list
parent_lock -> children
wait queue  -> all_list (trylock in the reverse path)
```

The timer handler never holds `timer_list.lock` while calling `schedule()`.

## Validation

KVM regression:

```text
at
symlink
link
posix
fifo
chroot
setsid
```

Plus repeated `sleep`, external commands, file creation/copy/move/link,
permissions, process listing, and signal/wait tests.
