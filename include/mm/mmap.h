#ifndef OS_MM_MMAP_H
#define OS_MM_MMAP_H

#include <stdbool.h>
#include <stdint.h>

struct pcb;

typedef struct vm_region {
    uint64_t start;
    uint64_t end;
    unsigned prot;
    struct vm_region *next;
} vm_region_t;

enum { VM_PROT_READ = 1, VM_PROT_WRITE = 2, VM_PROT_EXEC = 4 };
enum { VM_MAP_PRIVATE = 2, VM_MAP_FIXED = 16, VM_MAP_ANON = 32 };

int64_t sys_mmap(uint64_t hint, uint64_t length, int prot, int flags,
                 int fd, uint64_t offset);
int sys_munmap(uint64_t address, uint64_t length);
bool vm_address_allowed(const struct pcb *task, uint64_t address,
                        bool writable);
vm_region_t *vm_clone_regions(const vm_region_t *source);
void vm_free_regions(vm_region_t *regions);

#endif
