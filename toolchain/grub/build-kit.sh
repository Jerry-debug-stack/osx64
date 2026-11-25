#!/bin/sh
# Build matching BIOS images/modules and an osx64-native grub-mkimage.
set -eu

self=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo=$(CDPATH= cd -- "$self/../.." && pwd)
source=${GRUB_SOURCE_DIR:-"$repo/target/sdk-sources/src/grub-2.16"}
build="$repo/target/build/toolchain/grub"
kit="$repo/target/toolchain/grub/2.16"
jobs=${GRUB_JOBS:-4}
newlib=${GRUB_NEWLIB:-"$repo/target/sysroot/newlib"}

case $jobs in *[!0-9]*|'') echo 'GRUB_JOBS must be a positive integer' >&2; exit 2;; esac
[ "$jobs" -gt 0 ] || { echo 'GRUB_JOBS must be positive' >&2; exit 2; }
[ -f "$source/.osx64-source-ready" ] || {
    echo 'Prepare GRUB first: SRC_PACKAGES=grub make get_srcs' >&2; exit 2;
}
[ -s "$newlib/lib/libc.a" ] && [ -s "$newlib/lib/libm.a" ] || {
    echo 'Build newlib first: make newlib' >&2; exit 2;
}

# The Make stamp calls this script only when an input changed. Start each such
# build from clean generated directories so configure options cannot go stale.
rm -rf -- "$build/host" "$build/target" "$build/host-install"
mkdir -p "$build/host" "$build/target" "$build/include/sys"
cp "$repo/usr/newlib/include/termios.h" "$build/include/sys/termios.h"
cp "$repo/usr/newlib/include/sys/ioctl.h" "$build/include/sys/ioctl.h"
host_install="$build/host-install"

if [ ! -f "$build/host/Makefile" ]; then
    (cd "$build/host" && "$source/configure" \
        --target=i386 --with-platform=pc --prefix="$host_install" \
        --disable-werror --disable-nls --disable-efiemu \
        --disable-grub-mkfont --disable-grub-mount --disable-device-mapper)
fi
make -C "$build/host" -j"$jobs"
make -C "$build/host" install

export GRUB_NEWLIB="$newlib"
export GRUB_GCC_INCLUDE="$(gcc -print-file-name=include)"
export GRUB_INCLUDE_OVERLAY="$build/include"
export GRUB_LIBGCC="$(gcc -print-libgcc-file-name)"
: "${GRUB_CRT0:?set GRUB_CRT0 to the osx64 startup object}"
: "${GRUB_SYSCALLS:?set GRUB_SYSCALLS to the osx64 syscall adapter object}"
: "${GRUB_SYSAPI:?set GRUB_SYSAPI to the osx64 syscall assembly object}"
export GRUB_CRT0 GRUB_SYSCALLS GRUB_SYSAPI

if [ ! -f "$build/target/Makefile" ]; then
    (cd "$build/target" && \
        CC="$self/cross-gcc.sh" CXX=g++ \
        CFLAGS='-O2 -g -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L -D_POSIX_TIMERS -DSSIZE_MAX=9223372036854775807L' \
        "$source/configure" \
        --build=x86_64-linux-gnu --host=x86_64-elf --target=i386 \
        --with-platform=pc --prefix=/opt/osx64-grub/2.16 \
        --disable-werror --disable-nls --disable-efiemu \
        --disable-grub-mkfont --disable-grub-mount --disable-device-mapper \
        --without-liblzma --without-libzfs)
fi
make -C "$build/target/grub-core/lib/gnulib" -j"$jobs" all \
    CC="$self/cross-gcc.sh" \
    CFLAGS='-O2 -g -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L -D_POSIX_TIMERS -DSSIZE_MAX=9223372036854775807L'
make -C "$build/target" -j"$jobs" grub-mkimage \
    CC="$self/cross-gcc.sh" \
    CPP='gcc -E' \
    CFLAGS='-O2 -g -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L -D_POSIX_TIMERS -DSSIZE_MAX=9223372036854775807L' \
    LDFLAGS='-Wl,--allow-multiple-definition'

stage="$kit.tmp.$$"
rm -rf -- "$stage"
mkdir -p "$stage/bin"
cp -a "$host_install/lib/grub/i386-pc" "$stage/i386-pc"
cp "$stage/i386-pc/boot.img" "$stage/boot.img"
cp "$build/target/grub-mkimage" "$stage/bin/grub-mkimage"
strip "$stage/bin/grub-mkimage"
"$self/cross-gcc.sh" -o "$stage/bin/mkcore" "$repo/toolchain/native/grub-mkcore.c"
strip "$stage/bin/mkcore"
cp "$source/COPYING" "$stage/COPYING"
printf 'GRUB 2.16 BIOS kit; boot.img and i386-pc modules from one source build\n' > "$stage/MANIFEST"
test "$(stat -c %s "$stage/boot.img")" -eq 512
test -s "$stage/i386-pc/kernel.img"
test -s "$stage/i386-pc/diskboot.img"
test -s "$stage/i386-pc/normal.mod"
test -s "$stage/bin/grub-mkimage"
test -s "$stage/bin/mkcore"
touch "$stage/.ready"
rm -rf -- "$kit"
mkdir -p "$(dirname "$kit")"
mv -- "$stage" "$kit"
echo "GRUB BIOS kit: $kit"
