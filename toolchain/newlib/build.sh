#!/bin/sh
# Build the pruned x86_64-elf newlib for osx64.
set -eu

SELF=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$SELF/../.." && pwd)
SRC=${SRC:-"$SELF/src-4.6.0"}
BUILD_DIR=${BUILD_DIR:-"$ROOT/target/build/toolchain/newlib"}
PREFIX=${PREFIX:-"$ROOT/target/sysroot/newlib"}
CFLAGS_FOR_TARGET=${CFLAGS_FOR_TARGET:--O2 -fno-stack-protector -mstackrealign}
jobs=${NEWLIB_JOBS:-4}
case $jobs in *[!0-9]*|'') echo 'NEWLIB_JOBS must be positive' >&2; exit 2;; esac
[ "$jobs" -gt 0 ] || { echo 'NEWLIB_JOBS must be positive' >&2; exit 2; }
build_args=
if [ "${OSX_NATIVE_BUILD:-0}" = 1 ]; then
    # The top-level configure omits target-newlib for a native host/target
    # unless --with-newlib explicitly removes it from skipdirs.
    build_args='--build=x86_64-elf --host=x86_64-elf --with-newlib'
fi

if [ ! -f "$SRC/configure" ]; then
    echo "newlib source not found: $SRC" >&2
    exit 2
fi
. "$ROOT/toolchain/native/config-state.sh"
mkdir -p "$BUILD_DIR" "$PREFIX"
config_state_write "$BUILD_DIR" \
    "configure.sha256=$(sha256sum "$SRC/configure" | cut -d ' ' -f1)" \
    "configure.host.sha256=$(sha256sum "$SRC/newlib/configure.host" | cut -d ' ' -f1)" \
    "CC_FOR_TARGET=gcc -m64 AR_FOR_TARGET=ar AS_FOR_TARGET=as LD_FOR_TARGET=ld RANLIB_FOR_TARGET=ranlib CFLAGS_FOR_TARGET=$CFLAGS_FOR_TARGET" \
    "$SRC/configure $build_args --target=x86_64-elf --prefix=$PREFIX --disable-newlib-supplied-syscalls --disable-multilib --disable-newlib-multithread --enable-newlib-mb --enable-newlib-io-float --enable-newlib-io-c99-formats --enable-newlib-io-long-long --disable-libgloss"

if ! config_state_current "$BUILD_DIR"; then
    # Newlib's top-level distclean removes both old objects and configuration.
    if [ -f "$BUILD_DIR/Makefile" ]; then
        make -C "$BUILD_DIR" distclean
    fi
    (
        cd "$BUILD_DIR"

        CC_FOR_TARGET='gcc -m64' \
        AR_FOR_TARGET=ar \
        AS_FOR_TARGET=as \
        LD_FOR_TARGET=ld \
        RANLIB_FOR_TARGET=ranlib \
        CFLAGS_FOR_TARGET="$CFLAGS_FOR_TARGET" \
        "$SRC/configure" \
            $build_args \
            --target=x86_64-elf \
            --prefix="$PREFIX" \
            --disable-newlib-supplied-syscalls \
            --disable-multilib \
            --disable-newlib-multithread \
            --enable-newlib-mb \
            --enable-newlib-io-float \
            --enable-newlib-io-c99-formats \
            --enable-newlib-io-long-long \
            --disable-libgloss
    )
    config_state_save "$BUILD_DIR"
fi
cd "$BUILD_DIR"
if ! grep -q '^TARGET_CONFIGDIRS = .*newlib' Makefile; then
    echo 'newlib configure did not enable target-newlib' >&2
    exit 1
fi
make -j"$jobs" all-target-newlib
make install-target-newlib
TARGET_PREFIX="$PREFIX/x86_64-elf"
if [ ! -f "$TARGET_PREFIX/include/sys/cdefs.h" ] ||
   [ ! -f "$TARGET_PREFIX/lib/libc.a" ]; then
    echo 'newlib install did not produce its headers and libc.a' >&2
    exit 1
fi

# The pruned target tree does not enable all of libc/posix: its directory and
# process wrappers overlap the osx64 target. Compile only the upstream pattern
# matching implementation into the installed target archive.
POSIX_BUILD="$BUILD_DIR/osx64-posix"
POSIX_SRC="$SRC/newlib/libc/posix"
mkdir -p "$POSIX_BUILD"
GCC_INCLUDE=$(gcc -print-file-name=include)
# newlib hides lstat() for targets other than Cygwin/RTEMS.  osx64 has it
# through its syscall adapter; declare it only while compiling glob.c instead
# of enabling unrelated RTEMS header behavior.
GLOB_COMPAT="$POSIX_BUILD/glob-compat.h"
cat > "$GLOB_COMPAT" <<'GLOB_EOF'
#include <sys/types.h>
struct stat;
int lstat(const char *, struct stat *);
GLOB_EOF
for name in collate collcmp fnmatch glob regcomp regexec regerror regfree; do
    extra=
    [ "$name" = glob ] && extra="-include $GLOB_COMPAT"
    gcc -m64 -O2 -fno-builtin -fno-stack-protector -D_LIBC -D_GNU_SOURCE $extra \
        -nostdinc -isystem "$TARGET_PREFIX/include" -isystem "$GCC_INCLUDE" \
        -I"$POSIX_SRC" -c "$POSIX_SRC/$name.c" -o "$POSIX_BUILD/$name.o"
done
ar rcs "$TARGET_PREFIX/lib/libc.a" "$POSIX_BUILD"/*.o
ranlib "$TARGET_PREFIX/lib/libc.a"

# The osx64 Makefile uses the short sysroot prefix. Install-target-newlib writes
# under PREFIX/x86_64-elf, so publish the same files at PREFIX as well.
mkdir -p "$TARGET_PREFIX/include/sys"
cp "$ROOT/usr/newlib/include/sys/socket.h" "$TARGET_PREFIX/include/sys/socket.h"
cp "$ROOT/usr/newlib/include/sys/un.h" "$TARGET_PREFIX/include/sys/un.h"
cp "$ROOT/usr/newlib/include/sys/mman.h" "$TARGET_PREFIX/include/sys/mman.h"
mkdir -p "$PREFIX/lib" "$PREFIX/include"
cp "$TARGET_PREFIX/lib/libc.a" "$PREFIX/lib/libc.a"
cp "$TARGET_PREFIX/lib/libm.a" "$PREFIX/lib/libm.a"
cp -a "$TARGET_PREFIX/include/." "$PREFIX/include/"
echo "installed: $PREFIX"
