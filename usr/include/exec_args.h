#ifndef OS_EXEC_ARGS_H
#define OS_EXEC_ARGS_H

/* execv limits shared by the syscall boundary, stack builder, and user code.
 * Strings plus argv pointers must fit strictly below EXEC_ARG_BYTES_LIMIT. */
#define EXEC_MAX_ARGS        31
#define EXEC_ARG_BYTES_LIMIT 3072
#define EXEC_ARG_PAGE_SIZE   4096
#define EXEC_ARG_ALIGNMENT   8U

#endif
