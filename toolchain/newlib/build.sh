#!/bin/sh
# Build the pruned x86_64-elf newlib for osx64.
set -eu

SELF=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$SELF/../.." && pwd)
SRC=${SRC:-"$SELF/src-4.6.0"}
BUILD_DIR=${BUILD_DIR:-"$ROOT/target/build/toolchain/newlib"}
PREFIX=${PREFIX:-"$ROOT/target/sysroot/newlib"}
CFLAGS_FOR_TARGET=${CFLAGS_FOR_TARGET:-"-g -O2 -fno-stack-protector -mstackrealign"}

if [ ! -f "$SRC/configure" ]; then
    echo "newlib source not found: $SRC" >&2
    exit 2
fi
mkdir -p "$BUILD_DIR" "$PREFIX"
cd "$BUILD_DIR"

CC_FOR_TARGET='gcc -m64' \
AR_FOR_TARGET=ar \
AS_FOR_TARGET=as \
LD_FOR_TARGET=ld \
RANLIB_FOR_TARGET=ranlib \
CFLAGS_FOR_TARGET="$CFLAGS_FOR_TARGET" \
"$SRC/configure" \
    --target=x86_64-elf \
    --prefix="$PREFIX" \
    --disable-newlib-supplied-syscalls \
    --disable-multilib \
    --disable-newlib-multithread \
    --enable-newlib-io-float \
    --enable-newlib-io-c99-formats \
    --enable-newlib-io-long-long \
    --disable-libgloss

# Autotools does not treat changed configure flags as dependencies of existing
# libc objects. Rebuild them so a changed I/O profile reaches the archive.
if [ -f "$BUILD_DIR/x86_64-elf/newlib/Makefile" ]; then
    make -C "$BUILD_DIR/x86_64-elf/newlib" clean
fi
make -j"$(nproc)" all-target-newlib
make install-target-newlib

# The pruned target tree does not enable all of libc/posix: its directory and
# process wrappers overlap the osx64 target. Compile only the upstream pattern
# matching implementation into the installed target archive.
POSIX_BUILD="$BUILD_DIR/osx64-posix"
POSIX_SRC="$SRC/newlib/libc/posix"
TARGET_PREFIX="$PREFIX/x86_64-elf"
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
    gcc -m64 -g -O2 -fno-builtin -fno-stack-protector -D_LIBC -D_GNU_SOURCE $extra \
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
mkdir -p "$PREFIX/lib" "$PREFIX/include"
cp "$TARGET_PREFIX/lib/libc.a" "$PREFIX/lib/libc.a"
cp "$TARGET_PREFIX/lib/libm.a" "$PREFIX/lib/libm.a"
cp -a "$TARGET_PREFIX/include/." "$PREFIX/include/"
echo "installed: $PREFIX"
