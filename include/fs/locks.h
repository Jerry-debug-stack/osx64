#ifndef OS_FS_LOCKS_H
#define OS_FS_LOCKS_H

#include <stdint.h>
#include "fs/fs.h"

struct pcb;

int locks_init(void);

/* Whole-file advisory lock for flock(2). */
int flock_do(struct file *file, int operation);

/* POSIX byte-range advisory lock.  user points at struct flock. */
int fcntl_lock_do(struct file *file, int command, uintptr_t user,
                  struct pcb *owner);

/* Release on final file close (flock) or any fd close (record locks). */
void flock_release_file(struct file *file);
void posix_lock_close(struct pcb *owner, struct file *file);

#endif
