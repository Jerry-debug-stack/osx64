# newlib user ABI

This package provides the osx64 startup and syscall adapter for programs
linked against newlib. Native programs still use `usr/pub/native_api.asm`.

## Source and license

- Upstream: newlib 4.6.0 snapshot `20260123`
- Archive SHA-256: `6ff27e3bf022666f43f7802255be680eeff722ac181b1725d21e2e8318604ee3`
- License: the collection text in `usr/newlib/COPYING.NEWLIB` (installed as `os/licenses/newlib-LICENSE`); individual
  files can carry their own notice.

The vendored source and build instructions live in `toolchain/newlib/`.
`make` builds the library into `target/sysroot/newlib/` when needed.

## Link set

`makefile`'s `newlib_program` links:

- `usr/newlib/crt0.o`
- `usr/newlib/syscalls.o`
- the package object
- `usr/pub/sysapi.o` (raw `__os_sys_*` stubs)
- newlib `libc.a`, `libm.a`, and `libgcc`

It must not link the native `usr/pub` objects; those symbols come from newlib.

## Build notes

- Build newlib with `-fno-stack-protector`. The host GCC default emits
  `%fs:0x28` stack canaries; osx64 does not set up an FS/TLS base, so the first
  `printf` would fault at that instruction. The current library uses
  `CFLAGS_FOR_TARGET='-g -O2 -fno-stack-protector -mstackrealign'`.
- newlib does not install `stddef.h`/`stdarg.h`; those come from the compiler.
  The newlib objects use `-nostdinc -isystem <newlib>/include -isystem
  $(gcc -print-file-name=include)` so host libc headers do not leak in.
- The current C99 profile is built with `--enable-newlib-io-c99-formats`,
  `--enable-newlib-io-long-long`, and `--enable-newlib-io-float`, so `%zu`,
  long long conversions, and floating-point formats work.
- The target build also adds upstream newlib `fnmatch` and POSIX regex to
  `libc.a`. It does not enable the entire POSIX source directory, which would
  duplicate osx64's directory and process wrappers.
- `newlib_program` user sources no longer search `usr/include`; only the
  adapter's `syscalls.c` does, for `uerror.h`/`user_layout.h`. This avoids
  native headers shadowing newlib's `<math.h>` and friends.
- The default newlib configuration declares `read`/`write` with
  `_READ_WRITE_RETURN_TYPE` (`int` here), not `ssize_t`; the adapter matches
  those declarations and converts the raw `long` result.

## Current scope

`newlib_hello` and the selected sbase commands
exercise `printf`, `malloc/realloc/free`, `open/read/write/
lseek/close`, `select` over `poll`, `O_APPEND`, `fopen/fgets`, `isatty`, `stat`, `time`,
`argc/argv`, `errno`, and `getpid` in QEMU. The adapter also provides the
basic POSIX names used by newlib's reentrant layer. `select`/`poll` are
available. Anonymous `mmap` supports private mappings with read, write, and
no-access protection; `munmap` accepts partial ranges. Regular files support
private mappings as eager snapshots: mapping reads the file immediately,
does not advance its fd position, and never writes changes back. The EOF page
has a zero-filled tail; mapping further whole pages beyond EOF is rejected.
Shared, fixed-address, and executable mappings are not implemented. Other POSIX
interfaces such as full permission handling and threads remain incomplete.

`osctl` also uses newlib. Its release publication needs to detect a failed
device flush, so the adapter exposes `os_sync()` in `<osx64.h>` as an osx64
extension. Standard `sync()` remains the POSIX `void` interface.
`open(..., O_SYNC)` and `F_SETFL` now make successful ext2 and raw block
`write()` calls wait for the current system-wide sync. This is deliberately
stronger than a per-file flush until the kernel provides one; a failure on
another disk may therefore also fail an `O_SYNC` write. RAMFS and stream
descriptors do not run a device flush.

## Clock and TTY

- `clock_gettime` supports `CLOCK_REALTIME` and `CLOCK_MONOTONIC`; the latter
  uses `OS_SYS_CLOCK_GETMONOTONIC`.
- `clock_getres` reports the 200 µs kernel tick; `times` and
  `sysconf(_SC_CLK_TCK)` use the same 5000 Hz base.
- `usr/newlib/include/termios.h` maps `ICANON`, `ECHO`, `ISIG`, `ECHOE`,
  `ECHOK`, `IEXTEN`, `NOFLSH`, `ICRNL`/`INLCR`/`IGNCR`, `OPOST`/`ONLCR`,
  and the core control characters to the kernel line discipline.  Defaults
  include `ICRNL` and `OPOST | ONLCR`, so SSH/serial CR becomes a canonical
  newline and output newlines become CR LF.
- `TIOCGWINSZ` returns the PTY size.  `TIOCSWINSZ` updates a PTY; SSH
  window-change requests call the native `tty_setsize` path.
- `TCSADRAIN`/`TCSAFLUSH` are accepted but the current kernel does not
  implement output drain/flush ordering beyond its existing input flush.
- `select()` is implemented in the adapter as a conversion to the kernel
  `poll` path; `pselect()` is still absent.
- POSIX interval timers are implemented: `alarm`, `ualarm`,
  `getitimer`/`setitimer(ITIMER_REAL)`, and
  `timer_create/timer_settime/timer_gettime/timer_delete/
  timer_getoverrun` for `SIGEV_SIGNAL`/`SIGEV_NONE`.

## Historical P1 result (before the `/persist` layout)

QEMU serial, 4 CPUs, default image:

```
newlib hello: argc=3
argv[0]=newlib_hello
argv[1]=alpha
argv[2]=beta
env0=OS_ROOT=/root/os
malloc/realloc/free ok
read back (18): newlib file write
file io ok
isatty(1)=1
isatty(file)=0
append=one_twoline
stdio read: newlib stdio
stat size=18
time=1795013143
missing open=-1 errno=2
fopen missing null=1 errno=2
getpid=37
```

The same boot then ran POSIX `cat /root/newlib-test.txt`, POSIX
`wc -l /root/newlib-test.txt` (output `1 /root/newlib-test.txt`), POSIX
`tail -n 1`, and native `ls /root/os/bin`; all coexisted with the newlib
program. The serial harness passed 12/12, 8/8, 6/6, and 13/13 on separate runs.

This transcript predates the current `/run/os` release pointer and `/bin`
public path; its old `OS_ROOT` value is retained as test history.

`errno` needs both newlib's global `int errno` (used by `libc/reent`) and the
`errno` macro (used by direct libc calls); the adapter sets both in
`set_errno()`. This is verified through direct `open` and through `fopen`.

## Local build

```sh
make newlib
make
```

The temporary build is `target/build/toolchain/newlib/`; the installed
headers and archives are in `target/sysroot/newlib/`. Both are removed by
`make clean` and rebuilt on demand.
