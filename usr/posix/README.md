# POSIX source compatibility, first slice

This is an opt-in source interface for user programs. It is not a Linux binary
ABI or a full libc. Native programs continue to link `usr/pub/native_api.asm`
and receive negative `OS_ERR_*` syscall failures. POSIX programs link
`usr/pub/sysapi.asm`, `usr/posix/compat.c`, and `usr/posix/start.asm`; the raw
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
fork, exec, process IDs, kill, and wait. `waitpid` accepts a positive child PID
or `-1`, with optional `WNOHANG`; it reports ordinary exit and signal death
separately. Other POSIX facilities, including stdio, threads, permissions,
groups, and full `stat` metadata, are not yet supplied. `errno` is a process
global because user threads are not supported.
