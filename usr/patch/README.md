# GNU patch for osx64

The vendored archive is GNU patch 2.8 (`patch-2.8.tar.xz`, SHA-256
`f87cee69eec2b4fcbf60a396b030ad6aa3415f192aa5f7ee84cad5e11f7f5ae3`).
Upstream GPL notices are inside the source archive. `osx64.patch` is applied
at build time and contains the entire local delta:

- Gnulib's `stddef` wrapper must honor newlib's `__need_wint_t` request;
- newlib's `utime.h` needs `time_t` declared first;
- four Gnulib replacement functions need explicit `rpl_` symbol names with
  the osx64 compatibility headers;
- `getprogname` has an osx64 fallback (GNU patch itself sets its program name).

The target compiler wrapper undefines Linux's predefined macros because the
compiler runs on Linux but the output runs on osx64. Configure is given the
existing newlib `__fpending` implementation. All build products remain under
ignored `target/build/`. The program supports ordinary `patch -p1` workflows;
filesystem ownership and special-device behavior depend on the OS.
