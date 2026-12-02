#ifndef OS_MM_MMAP_H
#define OS_MM_MMAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct pcb;
struct file_page;
struct vm_shared_mapping;
struct inode;
struct iattr;

typedef struct vm_region {
    uint64_t start;
    uint64_t end;
    unsigned prot;
    struct vm_shared_mapping *shared;
    struct vm_region *next;
} vm_region_t;

enum { VM_PROT_READ = 1, VM_PROT_WRITE = 2, VM_PROT_EXEC = 4 };
enum { VM_MAP_SHARED = 1, VM_MAP_PRIVATE = 2, VM_MAP_FIXED = 16,
       VM_MAP_ANON = 32 };

int64_t sys_mmap(uint64_t hint, uint64_t length, int prot, int flags,
                 int fd, uint64_t offset);
int sys_munmap(uint64_t address, uint64_t length);
bool vm_address_allowed(const struct pcb *task, uint64_t address,
                        bool writable);
bool vm_address_shared(const struct pcb *task, uint64_t address);
void vm_init(void);
void vm_fork_lock(void);
void vm_fork_unlock(void);
vm_region_t *vm_clone_regions(const vm_region_t *source, uint64_t child_cr3);
void vm_free_regions(vm_region_t *regions, uint64_t cr3);
int vm_shared_fault(struct pcb *task, uint64_t address, uint64_t error);
int vm_shared_copy_begin(struct pcb *task, uint64_t address,
                         struct file_page **page);
int vm_shared_copy_begin_nofault(struct pcb *task, uint64_t address,
                                 struct file_page **page);
int vm_shared_snapshot_batch(struct file_page **pages, void **snapshots,
                             size_t count);
int vm_shared_set_size(struct inode *inode, struct iattr *attr);

#endif
