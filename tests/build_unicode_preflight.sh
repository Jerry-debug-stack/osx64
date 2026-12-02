#!/bin/sh
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$repo"
make -s sdk-runtime
key=$(make -s --eval='show-key:;@echo $(BUILD_CONFIG)' show-key)
object_dir="target/build/$key/usr/obj"
output=${1:-target/tests/unicode_preflight}
mkdir -p "$(dirname -- "$output")"
gcc_include=$(gcc -print-file-name=include)
libgcc=$(gcc -print-libgcc-file-name)
gcc -O2 -o "$output.o" -nostdinc \
    -isystem target/sysroot/newlib/include -isystem "$gcc_include" \
    -D__osx64__ -D_GNU_SOURCE -Iusr/newlib/include -Iusr/include \
    -m64 -ffreestanding -nostdlib -fno-builtin -fno-stack-protector \
    -mcmodel=large -mno-avx -mmmx -msse -mstackrealign \
    -c tests/unicode_preflight.c
ld -m elf_x86_64 --entry=_user_start -o "$output" \
    "$object_dir/newlib/crt0.o" "$object_dir/newlib/crti.o" \
    "$object_dir/newlib/syscalls.o" "$output.o" \
    "$object_dir/pub/sysapi.o" \
    target/sysroot/newlib/lib/libm.a target/sysroot/newlib/lib/libc.a \
    "$libgcc" "$object_dir/newlib/crtn.o"
rm -f "$output.o"
printf '%s\n' "$output"
