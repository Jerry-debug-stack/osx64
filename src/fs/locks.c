#include "fs/locks.h"
#include "const.h"
#include "fs/fcntl.h"
#include "task.h"
#include "mm/mm.h"
#include "lib/string.h"
#include "lib/wait_queue.h"

/* A single table lock and wait queue are sufficient for advisory-lock
 * traffic.  lock_wq.lock protects the two lists and the waiting tasks. */
static wait_queue_t lock_wq;
static list_head_t flock_list;
static list_head_t posix_list;
static bool lock_ready;

typedef struct flock_entry {
    list_head_t list;
    struct file *owner;
    inode_t *inode;
    bool exclusive;
} flock_entry_t;

typedef struct posix_lock {
    list_head_t list;
    struct pcb *owner;
    inode_t *inode;
    uint64_t start;
    uint64_t end;
    bool exclusive;
} posix_lock_t;

int locks_init(void)
{
    init_wait_queue(&lock_wq);
    INIT_LIST_HEAD(&flock_list);
    INIT_LIST_HEAD(&posix_list);
    lock_ready = true;
    return 0;
}

static void lock_wake(void)
{
    wake_up_all(&lock_wq);
}

/* ---- flock(2) --------------------------------------------------------- */

static flock_entry_t *flock_find(struct file *owner, inode_t *inode)
{
    list_head_t *pos;
    list_for_each(pos, &flock_list)
    {
        flock_entry_t *entry = container_of(pos, flock_entry_t, list);
        if (entry->owner == owner && entry->inode == inode)
            return entry;
    }
    return NULL;
}

static bool flock_conflict(struct file *owner, inode_t *inode, bool exclusive)
{
    list_head_t *pos;
    list_for_each(pos, &flock_list)
    {
        flock_entry_t *entry = container_of(pos, flock_entry_t, list);
        if (entry->owner == owner || entry->inode != inode)
            continue;
        if (exclusive || entry->exclusive)
            return true;
    }
    return false;
}

int flock_do(struct file *file, int operation)
{
    if (!lock_ready || !file || !file->inode)
        return OS_ERR_INVALID;

    bool unlock = !!(operation & LOCK_UN);
    bool shared = !!(operation & LOCK_SH);
    bool exclusive = !!(operation & LOCK_EX);
    bool nonblock = !!(operation & LOCK_NB);
    if (unlock) {
        if (shared || exclusive)
            return OS_ERR_INVALID;
    } else if (shared == exclusive) {
        return OS_ERR_INVALID;
    }
    if ((operation & ~(LOCK_SH | LOCK_EX | LOCK_NB | LOCK_UN)) != 0)
        return OS_ERR_INVALID;

    inode_t *inode = file->inode;
    flock_entry_t *fresh = kmalloc(sizeof(*fresh));
    if (!fresh && !unlock)
        return OS_ERR_NO_MEMORY;
    if (fresh)
        memset(fresh, 0, sizeof(*fresh));

    for (;;) {
        spin_lock(&lock_wq.lock);
        flock_entry_t *entry = flock_find(file, inode);

        if (unlock) {
            if (entry) {
                list_del_init(&entry->list);
                kfree(entry);
            }
            spin_unlock(&lock_wq.lock);
            if (fresh)
                kfree(fresh);
            lock_wake();
            return 0;
        }

        if (entry && entry->exclusive == exclusive) {
            spin_unlock(&lock_wq.lock);
            if (fresh)
                kfree(fresh);
            return 0;
        }

        if (!flock_conflict(file, inode, exclusive)) {
            if (!entry) {
                if (!fresh) {
                    spin_unlock(&lock_wq.lock);
                    return OS_ERR_NO_MEMORY;
                }
                entry = fresh;
                fresh = NULL;
                entry->owner = file;
                entry->inode = inode;
                list_add_tail(&entry->list, &flock_list);
            }
            entry->exclusive = exclusive;
            spin_unlock(&lock_wq.lock);
            if (fresh)
                kfree(fresh);
            lock_wake();
            return 0;
        }

        if (nonblock) {
            spin_unlock(&lock_wq.lock);
            if (fresh)
                kfree(fresh);
            return OS_ERR_AGAIN;
        }

        bool interrupted = sleep_on_interruptible_locked(&lock_wq);
        if (interrupted) {
            if (fresh)
                kfree(fresh);
            return OS_ERR_INTERRUPTED;
        }
    }
}

void flock_release_file(struct file *file)
{
    if (!lock_ready || !file)
        return;
    spin_lock(&lock_wq.lock);
    list_head_t *pos, *next;
    list_for_each_safe(pos, next, &flock_list)
    {
        flock_entry_t *entry = container_of(pos, flock_entry_t, list);
        if (entry->owner == file) {
            list_del_init(&entry->list);
            kfree(entry);
        }
    }
    spin_unlock(&lock_wq.lock);
    lock_wake();
}

/* ---- POSIX record locks ---------------------------------------------- */

static bool range_overlap(uint64_t a_start, uint64_t a_end, uint64_t b_start, uint64_t b_end)
{
    return a_start < b_end && b_start < a_end;
}

static int normalize_lock(struct file *file, const struct flock *fl, uint64_t *start, uint64_t *end,
                          bool *exclusive)
{
    if (!file || !file->inode || !fl)
        return OS_ERR_INVALID;

    int64_t base;
    switch (fl->l_whence) {
        case SEEK_SET:
            base = 0;
            break;
        case SEEK_CUR:
            base = (int64_t)file->pos;
            break;
        case SEEK_END:
            base = (int64_t)file->inode->size;
            break;
        default:
            return OS_ERR_INVALID;
    }

    __int128 raw_start = (__int128)base + (__int128)fl->l_start;
    if (raw_start < 0 || raw_start > UINT64_MAX)
        return OS_ERR_INVALID;

    uint64_t first = (uint64_t)raw_start;
    uint64_t last;
    if (fl->l_len == 0) {
        last = UINT64_MAX;
    } else if (fl->l_len > 0) {
        __int128 raw_end = (__int128)first + (__int128)fl->l_len;
        if (raw_end <= 0 || raw_end > UINT64_MAX)
            return OS_ERR_INVALID;
        last = (uint64_t)raw_end;
    } else {
        __int128 raw_end = (__int128)first;
        __int128 raw_new_start = raw_end + (__int128)fl->l_len;
        if (raw_new_start < 0)
            return OS_ERR_INVALID;
        first = (uint64_t)raw_new_start;
        last = (uint64_t)raw_end;
    }
    if (first == last)
        return OS_ERR_INVALID;

    switch (fl->l_type) {
        case F_RDLCK:
            *exclusive = false;
            break;
        case F_WRLCK:
            *exclusive = true;
            break;
        case F_UNLCK:
            *exclusive = false;
            break;
        default:
            return OS_ERR_INVALID;
    }
    *start = first;
    *end = last;
    return 0;
}

static bool posix_conflict(struct pcb *owner, inode_t *inode, uint64_t start, uint64_t end,
                           bool exclusive)
{
    list_head_t *pos;
    list_for_each(pos, &posix_list)
    {
        posix_lock_t *lock = container_of(pos, posix_lock_t, list);
        if (lock->owner == owner || lock->inode != inode)
            continue;
        if (!range_overlap(start, end, lock->start, lock->end))
            continue;
        if (exclusive || lock->exclusive)
            return true;
    }
    return false;
}

static posix_lock_t *posix_new(struct pcb *owner, inode_t *inode, uint64_t start, uint64_t end,
                               bool exclusive)
{
    posix_lock_t *lock = kmalloc(sizeof(*lock));
    if (!lock)
        return NULL;
    memset(lock, 0, sizeof(*lock));
    lock->owner = owner;
    lock->inode = inode;
    lock->start = start;
    lock->end = end;
    lock->exclusive = exclusive;
    return lock;
}

/* Remove all of owner's locks overlapping [start,end), splitting the
 * non-overlapping left and right pieces.  The table lock is held. */
static int posix_remove_overlap(struct pcb *owner, inode_t *inode, uint64_t start, uint64_t end)
{
    list_head_t *pos, *next;
    list_for_each_safe(pos, next, &posix_list)
    {
        posix_lock_t *lock = container_of(pos, posix_lock_t, list);
        if (lock->owner != owner || lock->inode != inode)
            continue;
        if (!range_overlap(start, end, lock->start, lock->end))
            continue;

        posix_lock_t *left = NULL, *right = NULL;
        if (lock->start < start) {
            left = posix_new(owner, inode, lock->start, start, lock->exclusive);
            if (!left)
                return OS_ERR_NO_MEMORY;
        }
        if (lock->end > end) {
            right = posix_new(owner, inode, end, lock->end, lock->exclusive);
            if (!right) {
                if (left)
                    kfree(left);
                return OS_ERR_NO_MEMORY;
            }
        }
        list_del_init(&lock->list);
        kfree(lock);
        if (left)
            list_add_tail(&left->list, &posix_list);
        if (right)
            list_add_tail(&right->list, &posix_list);
    }
    return 0;
}

static void posix_merge_owner(struct pcb *owner, inode_t *inode)
{
    bool changed;
    do {
        changed = false;
        list_head_t *pos;
        list_for_each(pos, &posix_list)
        {
            posix_lock_t *a = container_of(pos, posix_lock_t, list);
            if (a->owner != owner || a->inode != inode)
                continue;
            list_head_t *other;
            for (other = pos->next; other != &posix_list; other = other->next) {
                posix_lock_t *b = container_of(other, posix_lock_t, list);
                if (b->owner != owner || b->inode != inode || b->exclusive != a->exclusive)
                    continue;
                if (a->start > b->end || b->start > a->end)
                    continue;
                if (a->start > b->start)
                    a->start = b->start;
                if (a->end < b->end)
                    a->end = b->end;
                list_del_init(&b->list);
                kfree(b);
                changed = true;
                break;
            }
            if (changed)
                break;
        }
    } while (changed);
}

static int install_record_lock(struct pcb *owner, struct file *file, uint64_t start, uint64_t end,
                               bool exclusive, bool unlock)
{
    inode_t *inode = file->inode;
    posix_lock_t *fresh = NULL;
    if (!unlock) {
        fresh = posix_new(owner, inode, start, end, exclusive);
        if (!fresh)
            return OS_ERR_NO_MEMORY;
    }
    int error = posix_remove_overlap(owner, inode, start, end);
    if (error) {
        if (fresh)
            kfree(fresh);
        return error;
    }
    if (fresh)
        list_add_tail(&fresh->list, &posix_list);
    posix_merge_owner(owner, inode);
    return 0;
}

static void fill_user_flock(struct flock *out, const posix_lock_t *conflict)
{
    memset(out, 0, sizeof(*out));
    if (!conflict) {
        out->l_type = F_UNLCK;
        out->l_whence = SEEK_SET;
        return;
    }
    out->l_type = conflict->exclusive ? F_WRLCK : F_RDLCK;
    out->l_whence = SEEK_SET;
    out->l_start = (long)conflict->start;
    out->l_len = conflict->end == UINT64_MAX ? 0 : (long)(conflict->end - conflict->start);
    out->l_pid = (short)(conflict->owner ? conflict->owner->pid : 0);
}

int fcntl_lock_do(struct file *file, int command, uintptr_t user, struct pcb *owner)
{
    if (!lock_ready || !file || !file->inode || !owner || !user)
        return OS_ERR_INVALID;
    if (!user_buffer_accessible(owner->cr3, (const void *)user, sizeof(struct flock), true))
        return OS_ERR_BAD_ADDRESS;

    struct flock request;
    memcpy(&request, (const void *)user, sizeof(request));

    uint64_t start, end;
    bool exclusive;
    int error = normalize_lock(file, &request, &start, &end, &exclusive);
    if (error)
        return error;

    if (command == F_GETLK) {
        spin_lock(&lock_wq.lock);
        list_head_t *pos;
        posix_lock_t *conflict = NULL;
        list_for_each(pos, &posix_list)
        {
            posix_lock_t *lock = container_of(pos, posix_lock_t, list);
            if (lock->owner == owner || lock->inode != file->inode)
                continue;
            if (!range_overlap(start, end, lock->start, lock->end))
                continue;
            if (request.l_type == F_RDLCK && !lock->exclusive)
                continue;
            conflict = lock;
            break;
        }
        fill_user_flock(&request, conflict);
        spin_unlock(&lock_wq.lock);
        return copy_to_user((void *)user, &request, sizeof(request));
    }

    bool unlock = request.l_type == F_UNLCK;
    bool nonblock = command != F_SETLKW;
    for (;;) {
        spin_lock(&lock_wq.lock);
        if (unlock) {
            error = install_record_lock(owner, file, start, end, false, true);
            spin_unlock(&lock_wq.lock);
            lock_wake();
            return error;
        }
        if (!posix_conflict(owner, file->inode, start, end, exclusive)) {
            error = install_record_lock(owner, file, start, end, exclusive, false);
            spin_unlock(&lock_wq.lock);
            lock_wake();
            return error;
        }
        if (nonblock) {
            spin_unlock(&lock_wq.lock);
            return OS_ERR_AGAIN;
        }
        bool interrupted = sleep_on_interruptible_locked(&lock_wq);
        if (interrupted)
            return OS_ERR_INTERRUPTED;
    }
}

void posix_lock_close(struct pcb *owner, struct file *file)
{
    if (!lock_ready || !owner || !file || !file->inode)
        return;
    spin_lock(&lock_wq.lock);
    list_head_t *pos, *next;
    list_for_each_safe(pos, next, &posix_list)
    {
        posix_lock_t *lock = container_of(pos, posix_lock_t, list);
        if (lock->owner == owner && lock->inode == file->inode) {
            list_del_init(&lock->list);
            kfree(lock);
        }
    }
    spin_unlock(&lock_wq.lock);
    lock_wake();
}
