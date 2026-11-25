#!/bin/sh
# Compile a host-built GRUB utility for osx64, using the same newlib BSP as user programs.
set -eu

common="-m64 -ffreestanding -fno-stack-protector -fno-pie -mcmodel=large -mno-avx -mmmx -msse -mstackrealign -O2 -D__osx64__ -U__linux__ -nostdinc"
compile=0
for arg in "$@"; do
    case $arg in -c|-S|-E|-M|-MM) compile=1;; esac
done

if [ "$compile" -eq 1 ]; then
    exec gcc $common -isystem "$GRUB_NEWLIB/include" -isystem "$GRUB_GCC_INCLUDE" \
        -I"$GRUB_INCLUDE_OVERLAY" "$@"
fi

exec gcc $common -isystem "$GRUB_NEWLIB/include" -isystem "$GRUB_GCC_INCLUDE" \
    -I"$GRUB_INCLUDE_OVERLAY" -nostdlib -static -no-pie \
    -Wl,--build-id=none -Wl,-e,_user_start -Wl,--allow-multiple-definition \
    "$@" "$GRUB_CRT0" "$GRUB_SYSCALLS" "$GRUB_SYSAPI" \
    -L"$GRUB_NEWLIB/lib" -lm -lc "$GRUB_LIBGCC"
