#!/bin/sh
# Cross-compile native osx64 user programs using this checkout's newlib.
set -eu
: "${OSX_SRC_ROOT:?}"
: "${OSX_USER_OBJ_DIR:?}"
: "${OSX_NEWLIB_PREFIX:?}"
: "${OSX_GCC_INCLUDE:?}"
: "${OSX_LIBGCC:?}"
compile=0
for arg do
    case $arg in -c|-S|-E|-M|-MM) compile=1;; esac
done
if [ "$compile" -eq 1 ]; then
    exec gcc -m64 -ffreestanding -fno-builtin -fno-stack-protector \
        -fno-pie -mcmodel=large -mno-avx -mmmx -msse -mstackrealign \
        -U__linux__ -U__linux -Ulinux -D__osx64__ -nostdinc \
        -isystem "$OSX_NEWLIB_PREFIX/include" -isystem "$OSX_GCC_INCLUDE" \
        -I"$OSX_SRC_ROOT/usr/newlib/include" "$@"
fi
exec gcc -m64 -nostdlib -static -no-pie -fno-pie -Wl,--build-id=none \
    -Wl,-e,_user_start "$OSX_USER_OBJ_DIR/newlib/crt0.o" \
    "$OSX_USER_OBJ_DIR/newlib/crti.o" "$@" \
    "$OSX_USER_OBJ_DIR/newlib/syscalls.o" "$OSX_USER_OBJ_DIR/pub/sysapi.o" \
    -L"$OSX_NEWLIB_PREFIX/lib" -lm -lc "$OSX_LIBGCC" \
    "$OSX_USER_OBJ_DIR/newlib/crtn.o"
