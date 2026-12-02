#include "const.h"
#include "fs/fs.h"
#include "fs/poll.h"
#include "lib/irq_event.h"
#include "lib/string.h"
#include "lib/timer.h"
#include "mm/mm.h"
#include "task.h"
#include "upoll.h"
#include "uerror.h"

/* One event covers all descriptor kinds. The sequence is sampled before the
 * readiness pass, so a transition between that pass and sleep is retained. */
static irq_event_t poll_event;

void poll_init(void)
{
    (void)irq_event_init(&poll_event);
}

void poll_notify(void)
{
    irq_event_signal(&poll_event);
}

static unsigned file_ready(file_t *file)
{
    if (file->file_ops && file->file_ops->poll)
        return file->file_ops->poll(file);
    /* Regular and block files follow the usual poll contract: their
     * readiness does not promise that a physical I/O cannot take time. */
    unsigned ready = 0;
    int access = __atomic_load_n(&file->flags, __ATOMIC_ACQUIRE) & O_ACCMODE;
    if (file->file_ops && file->file_ops->read && access != O_WRONLY)
        ready |= OS_POLLIN;
    if (file->file_ops && file->file_ops->write && access != O_RDONLY)
        ready |= OS_POLLOUT;
    return ready;
}

int sys_poll(os_pollfd_t *user_fds, uint32_t count, int timeout_ms)
{
    if (count > NR_OPEN_DEFAULT)
        return OS_ERR_INVALID;
    pcb_t *task = get_current();
    size_t bytes = (size_t)count * sizeof(*user_fds);
    if (count && !user_buffer_accessible(task->cr3, user_fds, bytes, true))
        return OS_ERR_BAD_ADDRESS;
    os_pollfd_t fds[NR_OPEN_DEFAULT];
    if (count) memcpy(fds, user_fds, bytes);
    uint64_t now = hpet_time_ns();
    uint64_t delta = timeout_ms < 0 ? UINT64_MAX :
                     (uint64_t)timeout_ms * 1000000ULL;
    uint64_t deadline = delta == UINT64_MAX || UINT64_MAX - now < delta ?
                        UINT64_MAX : now + delta;
    for (;;) {
        uint64_t seen = irq_event_sequence(&poll_event);
        int ready_count = 0;
        for (uint32_t i = 0; i < count; i++) {
            short result = 0;
            int fd = fds[i].fd;
            if (fd >= 0) {
                file_t *file = fd < NR_OPEN_DEFAULT ? task->fds[fd].file : NULL;
                if (!file)
                    result = OS_POLLNVAL;
                else {
                    unsigned mask = file_ready(file);
                    result = (short)(mask & ((unsigned short)fds[i].events |
                                 OS_POLLERR | OS_POLLHUP | OS_POLLNVAL));
                }
            }
            fds[i].revents = result;
            if (result) ready_count++;
        }
        if (ready_count || !timeout_ms ||
            (deadline != UINT64_MAX && hpet_time_ns() >= deadline)) {
            if (count && copy_to_user(user_fds, fds, bytes) < 0)
                return OS_ERR_BAD_ADDRESS;
            return ready_count;
        }
        wait_result_t result = irq_event_wait_until(&poll_event, &seen,
                                                    deadline);
        if (result == WAIT_INTERRUPTED) return OS_ERR_INTERRUPTED;
        /* Recheck even after timeout: an event at the deadline wins. */
    }
}
