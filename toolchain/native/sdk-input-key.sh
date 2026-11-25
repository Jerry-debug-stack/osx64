#!/bin/sh
# Fingerprint the inputs consumed by the repository-local native SDK build.
set -eu
repo=$1
src=$2
user_obj=$3
root="$repo/target/build/sdk"
mkdir -p "$root"
input=$(mktemp "$root/.inputs.XXXXXX")
trap 'rm -f -- "$input"' EXIT HUP INT TERM

printf '%s\n' 'sdk-input-key-v1' "$user_obj" > "$input"
for tool in gcc g++ ld as make; do
    path=$(command -v "$tool")
    sha256sum "$path" >> "$input"
done
sha256sum "$repo/makefile" "$repo/toolchain/newlib/build.sh" \
    "$repo/target/sysroot/newlib/lib/libc.a" \
    "$repo/target/sysroot/newlib/lib/libm.a" \
    "$user_obj/newlib/crt0.o" "$user_obj/newlib/crti.o" \
    "$user_obj/newlib/crtn.o" "$user_obj/newlib/syscalls.o" \
    "$user_obj/pub/sysapi.o" >> "$input"

# Prepared upstream trees are editable. Metadata over their working files is
# cheap to scan, while their Git history and downloaded archives are irrelevant.
for tree in \
    "$src/gcc-16.2.0" "$src/binutils-2.47" "$src/gmp-6.3.0" \
    "$src/mpfr-4.2.1" "$src/mpc-1.3.1" "$src/make-4.4.1" \
    "$src/nasm-3.02" "$src/mawk-1.3.4-20260302" \
    "$repo/toolchain/native" \
    "$repo/usr/newlib/include" "$repo/target/sysroot/newlib/include"; do
    find "$tree" -path '*/.git' -prune -o \
        \( -type f -o -type l \) ! -name '*.md' \
        -printf '%p\t%y\t%s\t%T@\t%l\n' \
        >> "$input"
done
LC_ALL=C sort -o "$input" "$input"
sha256sum "$input" | cut -d ' ' -f1
