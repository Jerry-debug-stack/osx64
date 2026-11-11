#ifndef OS_USER_LAYOUT_H
#define OS_USER_LAYOUT_H

/* Shared virtual address layout for the kernel and freestanding user code. */
#define USER_ELF_END    0x400000000000ULL
#define USER_HEAP_START USER_ELF_END
#define USER_HEAP_END   0x700000000000ULL
#define USER_STACK_TOP  0x800000000000ULL

#endif
