#!/bin/sh
# Portable content key: sbase find/sort/sha256sum are sufficient on osx64.
set -eu
repo=$1
seed=$2
user_obj=$3
src="$repo/target/sdk-sources/src"
root="$repo/target/build/native-sdk"
mkdir -p "$root"
list=$(mktemp "$root/.inputs.XXXXXX")
sorted="$list.sorted"
trap 'rm -f -- "$list" "$sorted"' EXIT HUP INT TERM
printf '%s\n' 'native-sdk-input-key-v1' > "$list"
sha256sum "$seed/bin/gcc" "$seed/bin/g++" "$seed/bin/awk" \
    "$repo/makefile" "$repo/toolchain/newlib/build.sh" \
    "$repo/target/sysroot/newlib/lib/libc.a" \
    "$repo/target/sysroot/newlib/lib/libm.a" \
    "$user_obj/newlib/crt0.o" "$user_obj/newlib/crti.o" \
    "$user_obj/newlib/crtn.o" "$user_obj/newlib/syscalls.o" \
    "$user_obj/pub/sysapi.o" >> "$list"
for tree in "$src/gcc-16.2.0" "$src/binutils-2.47" \
    "$src/gmp-6.3.0" "$src/mpfr-4.2.1" "$src/mpc-1.3.1" \
    "$src/make-4.4.1" "$src/nasm-3.02" \
    "$src/mawk-1.3.4-20260302" "$repo/usr/newlib/include"; do
    find "$tree" -path '*/.git' -prune -o -type f \
        -exec sha256sum {} + >> "$list"
done
for script in "$repo/toolchain/native/"*.sh; do
    sha256sum "$script" >> "$list"
done
sort "$list" > "$sorted"
sha256sum "$sorted" | cut -d ' ' -f1
