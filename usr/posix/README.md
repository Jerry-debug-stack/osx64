# POSIX source compatibility

This is an opt-in source interface for user programs. It is not a Linux binary
ABI or a full libc. Native programs continue to link `usr/pub/native_api.asm`
and receive negative `OS_ERR_*` syscall failures. POSIX programs link
`usr/pub/sysapi.asm`, `usr/posix/compat.c`, `usr/posix/stdio.c`,
`usr/posix/stdlib.c`, and `usr/posix/start.asm`; the raw
stubs have `__os_sys_` names, so wrappers can own `open`, `read`, and the other
standard names. The two link sets must not be combined.

A package can call `posix_program` in its Makefile in place of `user_program`:

```make
$(eval $(call posix_program,example,usr/example/main.c,os/bin/example,example))
```

The POSIX build adds `usr/posix/include` before `usr/include`. Its entry point
calls `main(int argc, char **argv)` with the executable name in `argv[0]` and
exports `environ`. Wrappers translate kernel failures to `-1` and `errno`.

The current headers and wrappers cover basic file descriptors, paths, pipes,
fork, exec, process IDs, signals, kill, and wait. `waitpid` accepts a positive
child PID or `-1`, with optional `WNOHANG`; it reports ordinary exit and signal
death separately. A small stdio/stdlib subset supports the selected sbase
commands: input buffering, direct output, `getline`, and a limited set of
`printf` conversions. It does not provide general libc behavior or full
POSIX `stat`, permissions, groups, or threads. `errno` is process-global
because user threads are not supported.
