#ifndef OS_EXEC_ARGS_H
#define OS_EXEC_ARGS_H

/* exec limits shared by the syscall boundary and stack builder.
 * argv and envp strings plus both pointer arrays share this byte limit. */
#define EXEC_MAX_ARGS        96
#define EXEC_ARG_BYTES_LIMIT 12288
#define EXEC_ARG_AREA_SIZE   16384
#define EXEC_ARG_ALIGNMENT   8U

#endif
