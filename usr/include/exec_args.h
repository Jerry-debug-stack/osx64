#ifndef OS_EXEC_ARGS_H
#define OS_EXEC_ARGS_H

/* exec limits shared by the syscall boundary and stack builder.
 * argv and envp strings plus both pointer arrays share this byte limit. */
#define EXEC_MAX_ARGS        1024
#define EXEC_ARG_BYTES_LIMIT 61440
#define EXEC_ARG_AREA_SIZE   65536
#define EXEC_ARG_ALIGNMENT   8U
/* sysconf(_SC_ARG_MAX) leaves room for pointer terminators, alignment and
 * callers that batch arguments before accounting for the next entry. */
#define EXEC_ARG_PUBLIC_MAX  (EXEC_ARG_BYTES_LIMIT - 4096)

#endif
