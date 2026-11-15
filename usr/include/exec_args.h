#ifndef OS_EXEC_ARGS_H
#define OS_EXEC_ARGS_H

/* exec limits shared by the syscall boundary and stack builder.
 * argv and envp strings plus both pointer arrays share this byte limit. */
#define EXEC_MAX_ARGS        31
#define EXEC_ARG_BYTES_LIMIT 3072
#define EXEC_ARG_PAGE_SIZE   4096
#define EXEC_ARG_ALIGNMENT   8U

#endif
