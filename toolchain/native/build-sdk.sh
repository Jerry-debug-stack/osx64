#!/bin/sh
# Rebuild the target-native GCC driver with its final on-target prefix.
# The source and host cross tools are external inputs, not image contents.
set -eu

: "${TOOLCHAIN_SOURCE_ROOT:?set TOOLCHAIN_SOURCE_ROOT to the toolchain-src tree}"
: "${NATIVE_SUPPORT_ROOT:?set NATIVE_SUPPORT_ROOT to the previous native package and build support}"
: "${NATIVE_BUILD_ROOT:?set NATIVE_BUILD_ROOT to a fresh build directory}"
: "${SDK_STAGING_ROOT:?set SDK_STAGING_ROOT to an empty package directory}"

src=$TOOLCHAIN_SOURCE_ROOT/src/gcc-clean
host=$TOOLCHAIN_SOURCE_ROOT/host-gcc
support=$NATIVE_SUPPORT_ROOT
prefix=/opt/osx64-sdk/v1
build=$NATIVE_BUILD_ROOT/gcc
stage=$SDK_STAGING_ROOT$prefix

test -x "$src/configure"
test -x "$host/bin/x86_64-elf-gcc"
test -d "$support/package/root/toolchain"
test ! -e "$build"
test ! -e "$stage"
mkdir -p "$build" "$stage"
cp -a "$support/package/root/toolchain/." "$stage/"

export PATH="$host/bin:$TOOLCHAIN_SOURCE_ROOT/target-wrap:$support/build-time-tools:$PATH"
export CC="$host/bin/x86_64-elf-gcc"
export CXX="$host/bin/x86_64-elf-g++"
export CFLAGS='-g -mstackrealign -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L -D_POSIX_TIMERS=1'
export CXXFLAGS="$CFLAGS"

cd "$build"
"$src/configure" \
    --build=x86_64-linux-gnu --host=x86_64-elf --target=x86_64-elf \
    --prefix="$prefix" --with-sysroot="$prefix/sysroot" \
    --with-build-sysroot="$support/build-sysroot" \
    --with-build-time-tools="$support/build-time-tools" \
    --with-native-system-header-dir=/usr/include \
    --with-gmp="$TOOLCHAIN_SOURCE_ROOT/target-gmp" \
    --with-mpfr="$TOOLCHAIN_SOURCE_ROOT/target-mpfr" \
    --with-mpc="$TOOLCHAIN_SOURCE_ROOT/target-mpc" \
    --with-newlib --enable-languages=c --enable-threads=single \
    --disable-gcov --disable-bootstrap --disable-shared --enable-static \
    --disable-nls --disable-libssp --disable-libquadmath --disable-libgomp \
    --disable-libatomic --disable-libstdcxx-threads \
    --disable-libstdcxx-time --disable-libstdcxx-pch \
    --disable-libstdcxx-debug --disable-libstdcxx-parallel \
    --disable-tls --disable-lto --disable-plugin --disable-multilib \
    --disable-libgloss --without-isl --without-zstd
make -j"${BUILD_JOBS:-8}" all-gcc
make DESTDIR="$SDK_STAGING_ROOT" install-gcc

# install-gcc leaves cc1 with extensive DWARF, larger than tarx's 256 MiB
# extraction budget. Preserve functional symbols while dropping debug data.
find "$stage/bin" "$stage/libexec" -type f -exec sh -c '
    for file do
        case $(file -b "$file") in
            ELF*) strip --strip-debug "$file" ;;
        esac
    done
' sh {} +

# The copied libgcc/newlib and native assembler/linker are prefix-independent;
# only GCC embedded the old absolute prefix and therefore needs this rebuild.
test -s "$stage/bin/gcc"
test -s "$stage/bin/as"
test -s "$stage/bin/ld"
test -s "$stage/sysroot/usr/lib/libc.a"

# tarx on osx64 deliberately accepts only regular files and directories.
# Resolve this package's internal symlinks/hardlinks in the transport archive;
# the install-time selector and public command links are created separately.
tar --format=ustar --dereference --hard-dereference \
    -cf "$NATIVE_BUILD_ROOT/sdk-v1.tar" -C "$stage" .
