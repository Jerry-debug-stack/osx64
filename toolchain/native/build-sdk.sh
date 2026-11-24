#!/bin/sh
# Rebuild the target-native GCC driver with its final on-target prefix.
# The source and host cross tools are external inputs, not image contents.
set -eu

: "${TOOLCHAIN_SOURCE_ROOT:?set TOOLCHAIN_SOURCE_ROOT to the toolchain-src tree}"
: "${NATIVE_SUPPORT_ROOT:?set NATIVE_SUPPORT_ROOT to the previous native package and build support}"
: "${NATIVE_BUILD_ROOT:?set NATIVE_BUILD_ROOT to a fresh build directory}"
: "${SDK_STAGING_ROOT:?set SDK_STAGING_ROOT to an empty package directory}"

version=${SDK_VERSION:-v2}
languages=${SDK_LANGUAGES:-c,c++}
case $version in
    v[0-9]*)
        case ${version#v} in *[!0-9]*|'')
            echo "SDK_VERSION must contain only a v followed by digits" >&2
            exit 2 ;;
        esac ;;
    *) echo "SDK_VERSION must be a version directory such as v2" >&2; exit 2 ;;
esac
case $languages in
    c|c,c++) ;;
    *) echo "SDK_LANGUAGES must be c or c,c++" >&2; exit 2 ;;
esac

src=$TOOLCHAIN_SOURCE_ROOT/src/gcc-clean
host=$TOOLCHAIN_SOURCE_ROOT/host-gcc
support=$NATIVE_SUPPORT_ROOT
prefix=/opt/osx64-sdk/$version
build=$NATIVE_BUILD_ROOT/gcc
stage=$SDK_STAGING_ROOT$prefix

test -x "$src/configure"
test -x "$host/bin/x86_64-elf-gcc"
test -d "$support/package/root/toolchain"
test ! -e "$build"
test ! -e "$stage"
mkdir -p "$build" "$stage"
cp -a "$support/package/root/toolchain/." "$stage/"
# GCC's newlib specs select -lg whenever a compile uses -g (including -g0).
# Our newlib build has no separate debugging libc; the same libc.a is valid.
if [ ! -e "$stage/sysroot/usr/lib/libg.a" ]; then
    ln -s libc.a "$stage/sysroot/usr/lib/libg.a"
fi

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
    --with-newlib --enable-languages="$languages" --enable-threads=single \
    --disable-gcov --disable-bootstrap --disable-shared --enable-static \
    --disable-nls --disable-libssp --disable-libquadmath --disable-libgomp \
    --disable-libatomic --disable-libstdcxx-threads \
    --disable-libstdcxx-time --disable-libstdcxx-pch \
    --disable-libstdcxx-debug --disable-libstdcxx-parallel \
    --disable-tls --disable-lto --disable-plugin --disable-multilib \
    --disable-libgloss --without-isl --without-zstd
make -j"${BUILD_JOBS:-8}" all-gcc
make DESTDIR="$SDK_STAGING_ROOT" install-gcc

if [ "$languages" = c,c++ ]; then
    # These are target x86_64-elf archives and headers, built by the host
    # cross toolchain. The host's cc1plus executable is Linux-only and must
    # never be copied into the osx64 package.
    cxx_headers=$host/x86_64-elf/include/c++/16.2.0
    cxx_libs=$host/x86_64-elf/lib
    test -d "$cxx_headers"
    test -s "$cxx_libs/libstdc++.a"
    test -s "$cxx_libs/libsupc++.a"
    mkdir -p "$stage/include/c++" "$stage/sysroot/usr/lib"
    cp -a "$cxx_headers" "$stage/include/c++/"
    cp -- "$cxx_libs/libstdc++.a" "$cxx_libs/libsupc++.a" \
        "$stage/sysroot/usr/lib/"
fi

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
if [ "$languages" = c,c++ ]; then
    test -s "$stage/bin/g++"
    test -s "$stage/libexec/gcc/x86_64-elf/16.2.0/cc1plus"
    test -s "$stage/sysroot/usr/lib/libstdc++.a"
fi

# tarx on osx64 deliberately accepts only regular files and directories.
# Resolve this package's internal symlinks/hardlinks in the transport archive;
# the install-time selector and public command links are created separately.
tar --format=ustar --dereference --hard-dereference \
    -cf "$NATIVE_BUILD_ROOT/sdk-$version.tar" -C "$stage" .
