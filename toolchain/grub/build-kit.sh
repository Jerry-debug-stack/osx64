#!/bin/sh
# Build matching BIOS images/modules and an osx64-native grub-mkimage.
set -eu

self=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo=$(CDPATH= cd -- "$self/../.." && pwd)
. "$repo/toolchain/native/config-state.sh"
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

mkdir -p "$build/include/sys"
cp "$repo/usr/newlib/include/termios.h" "$build/include/sys/termios.h"
cp "$repo/usr/newlib/include/sys/ioctl.h" "$build/include/sys/ioctl.h"
host_install="$build/host-install"
host_state="$build/config-host"
config_state_write "$host_state" \
    "configure.sha256=$(sha256sum "$source/configure" | cut -d ' ' -f1)" \
    "$source/configure --target=i386 --with-platform=pc --prefix=$host_install" \
    '--disable-werror --disable-nls --disable-efiemu' \
    '--disable-grub-mkfont --disable-grub-mount --disable-device-mapper'

if ! config_state_current "$host_state" "$build/host/Makefile"; then
    # GRUB's generated tree is replaced only when its configure inputs change.
    rm -rf -- "$build/host" "$host_install"
    mkdir -p "$build/host"
    (cd "$build/host" && "$source/configure" \
        --target=i386 --with-platform=pc --prefix="$host_install" \
        --disable-werror --disable-nls --disable-efiemu \
        --disable-grub-mkfont --disable-grub-mount --disable-device-mapper)
    config_state_save "$host_state"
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
target_cflags='-O2 -g -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L -D_POSIX_TIMERS -DSSIZE_MAX=9223372036854775807L'
target_state="$build/config-target"
config_state_write "$target_state" \
    "configure.sha256=$(sha256sum "$source/configure" | cut -d ' ' -f1)" \
    "CC=$self/cross-gcc.sh CXX=g++ CFLAGS=$target_cflags" \
    "GRUB_NEWLIB=$GRUB_NEWLIB GRUB_GCC_INCLUDE=$GRUB_GCC_INCLUDE GRUB_INCLUDE_OVERLAY=$GRUB_INCLUDE_OVERLAY GRUB_LIBGCC=$GRUB_LIBGCC" \
    "GRUB_CRT0=$GRUB_CRT0 GRUB_SYSCALLS=$GRUB_SYSCALLS GRUB_SYSAPI=$GRUB_SYSAPI" \
    "$source/configure --build=x86_64-linux-gnu --host=x86_64-elf --target=i386" \
    '--with-platform=pc --prefix=/opt/osx64-grub/2.16' \
    '--disable-werror --disable-nls --disable-efiemu' \
    '--disable-grub-mkfont --disable-grub-mount --disable-device-mapper' \
    '--without-liblzma --without-libzfs'

if ! config_state_current "$target_state" "$build/target/Makefile"; then
    rm -rf -- "$build/target"
    mkdir -p "$build/target"
    (cd "$build/target" && \
        CC="$self/cross-gcc.sh" CXX=g++ \
        CFLAGS="$target_cflags" \
        "$source/configure" \
        --build=x86_64-linux-gnu --host=x86_64-elf --target=i386 \
        --with-platform=pc --prefix=/opt/osx64-grub/2.16 \
        --disable-werror --disable-nls --disable-efiemu \
        --disable-grub-mkfont --disable-grub-mount --disable-device-mapper \
        --without-liblzma --without-libzfs)
    config_state_save "$target_state"
fi
make -C "$build/target/grub-core/lib/gnulib" -j"$jobs" all \
    CC="$self/cross-gcc.sh" \
    CFLAGS="$target_cflags"
make -C "$build/target" -j"$jobs" grub-mkimage \
    CC="$self/cross-gcc.sh" \
    CPP='gcc -E' \
    CFLAGS="$target_cflags" \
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
