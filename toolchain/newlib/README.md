# Vendored newlib for osx64

`src-4.6.0/` is the pruned newlib 4.6.0.20260123 source from the former
`/home/jerry/Develop/osdev/newlib` checkout, branch `osx64`, commit
`7dcaaec0990797e6c3811da789387a0bae61843c`. The upstream archive is
`newlib-4.6.0.20260123.tar.gz`, SHA-256
`6ff27e3bf022666f43f7802255be680eeff722ac181b1725d21e2e8318604ee3`.
The source's own copyright and license notices remain with the files; see
`src-4.6.0/COPYING*` and `usr/newlib/COPYING.NEWLIB`.

The source tree retains the x86_64 machine implementation, osx64 sys/dirent
and POSIX adapters, and newlib/libm. Its previous repository removed other
machine targets and libgloss. osx64 changes include target selection,
`sigsetjmp` declarations, public `getline`/`getdelim`, and the dirent port.
`newlib/libc/include/sys/config.h` comes from the same upstream archive; the
upstream `config.h` ignore pattern had excluded this required source header
from the former Git repository.
`build.sh` includes the uncommitted build-script improvements from that
checkout: a local prefix, `-mstackrealign`, and selective `glob` compilation.

Build from the osx64 root with `make newlib` or let `make` build it as a
dependency of newlib user programs. The script uses the host GCC, binutils,
and make to create `target/build/toolchain/newlib/` and installs headers and
archives into `target/sysroot/newlib/`. These paths are under the ignored
`target/` directory. `make clean` removes them, then the next `make` rebuilds
newlib. Any vendored source or `build.sh` change also triggers a rebuild.

The build disables stack protection, multilib, newlib multithreading, and
libgloss; it enables float, C99, and long-long I/O formats. It adds selected
upstream `fnmatch`, `glob`, and regex sources to `libc.a`, without enabling
the whole POSIX directory, whose process wrappers overlap the osx64 port.
The library's `libc.a`/`libm.a` and headers are then copied to the short
sysroot paths used by the main Makefile.

The osx64-specific startup code, syscall adapter, and public-header overlays
stay in `usr/newlib/`. A native target GCC built outside this repository may
contain absolute paths to the old sysroot; rebuild or reconfigure that GCC
before treating this new sysroot as its default.
