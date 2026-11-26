#!/bin/sh
# osx64 seed SDK + prepared upstream trees -> a repo-local native SDK.
set -eu
self=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo=$(CDPATH= cd -- "$self/../.." && pwd)
. "$self/config-state.sh"
src="$repo/target/sdk-sources/src"
root="$repo/target/build/native-sdk"
deps="$root/deps"
sysroot="$root/sysroot"
dest="$root/package"
prefix=/opt/osx64-sdk/v3
stage="$dest$prefix"
release="$repo/sdk/root$prefix"
target=x86_64-elf
jobs=${SDK_JOBS:-4}
case $jobs in *[!0-9]*|'') echo 'SDK_JOBS must be positive' >&2; exit 2;; esac
[ "$jobs" -gt 0 ] || { echo 'SDK_JOBS must be positive' >&2; exit 2; }
: "${SDK_USER_OBJ_DIR:?}"
seed=${TARGET_SDK_SEED:-/opt/osx64-sdk/current}
[ "$(gcc -dumpmachine)" = "$target" ] || {
    echo 'The seed compiler must target x86_64-elf' >&2; exit 2;
}
for directory in gcc-16.2.0 binutils-2.47 gmp-6.3.0 \
    mpfr-4.2.1 mpc-1.3.1 make-4.4.1 nasm-3.02 \
    mawk-1.3.4-20260302; do
    [ -f "$src/$directory/.osx64-source-ready" ] || {
        echo "Missing prepared source: $src/$directory" >&2; exit 2;
    }
done
mkdir -p "$root" "$deps" "$sysroot/usr" "$dest"
export MAKEINFO=true
export CC=gcc CXX=g++
seed_hash=$(sha256sum "$seed/bin/gcc" "$seed/bin/g++" | sha256sum | cut -d ' ' -f1)

configure_component() {
    component=$1; source=$2; shift 2
    obj="$root/$component"; state="$root/config-$component"
    config_state_write "$state" \
        "configure.sha256=$(sha256sum "$source/configure" | cut -d ' ' -f1)" \
        "seed.sha256=$seed_hash runtime.sha256=${runtime_hash-}" \
        "CC=${CC-} CXX=${CXX-} CFLAGS=$CFLAGS CXXFLAGS=$CXXFLAGS LDFLAGS=$LDFLAGS" \
        "$@"
    if config_state_current "$state" "$obj/Makefile"; then return; fi
    rm -rf -- "$obj"
    mkdir -p "$obj"
    (cd "$obj" && "$source/configure" "$@")
    config_state_save "$state"
}

echo '[target-sdk 1/6] newlib and startup objects'
OSX_NATIVE_BUILD=1 NEWLIB_JOBS="$jobs" make -C "$repo" sdk-runtime
rm -rf -- "$sysroot/usr/include"
mkdir -p "$sysroot/usr/include" "$sysroot/usr/lib"
cp -R "$repo/target/sysroot/newlib/include/." "$sysroot/usr/include/"
for header in $(cd "$repo/usr/newlib/include" && find . -type f); do
    if ! grep -q '#include_next' "$repo/usr/newlib/include/$header"; then
        mkdir -p "$sysroot/usr/include/$(dirname "$header")"
        cp "$repo/usr/newlib/include/$header" "$sysroot/usr/include/$header"
    fi
done
cp "$repo/target/sysroot/newlib/lib/libc.a" \
   "$repo/target/sysroot/newlib/lib/libm.a" "$sysroot/usr/lib/"
cp "$SDK_USER_OBJ_DIR/newlib/crt0.o" "$SDK_USER_OBJ_DIR/newlib/crti.o" \
   "$SDK_USER_OBJ_DIR/newlib/crtn.o" "$SDK_USER_OBJ_DIR/newlib/syscalls.o" \
   "$SDK_USER_OBJ_DIR/pub/sysapi.o" "$sysroot/usr/lib/"
ln -sf libc.a "$sysroot/usr/lib/libg.a"
runtime_hash=$(sha256sum "$sysroot/usr/lib/libc.a" \
    "$sysroot/usr/lib/libm.a" "$sysroot/usr/lib/syscalls.o" | \
    sha256sum | cut -d ' ' -f1)
input_key=$(sh "$self/native-sdk-input-key.sh" "$repo" "$seed" "$SDK_USER_OBJ_DIR")
published_key="$root/.published-input-key"
if [ -f "$published_key" ] && [ "$(cat "$published_key")" = "$input_key" ] &&
   [ -x "$release/bin/gcc" ] && [ -x "$release/bin/g++" ] &&
   [ -s "$release/sysroot/usr/lib/libc.a" ]; then
    echo "Native SDK up to date: $release"
    exit 0
fi
export CFLAGS='-std=gnu11 -O2 -g -mstackrealign -fno-stack-protector -fno-pie -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L'
export CXXFLAGS='-O2 -g -mstackrealign -fno-stack-protector -fno-pie -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L'
export LDFLAGS='-static -no-pie'

echo '[target-sdk 2/6] GMP, MPFR, MPC'
configure_component gmp "$src/gmp-6.3.0" \
    --build="$target" --host="$target" --prefix="$deps" \
    --disable-shared --enable-static --disable-assembly
make -C "$root/gmp" -j"$jobs"
make -C "$root/gmp" install
configure_component mpfr "$src/mpfr-4.2.1" \
    --build="$target" --host="$target" --prefix="$deps" \
    --with-gmp="$deps" --disable-shared --enable-static
make -C "$root/mpfr" -j"$jobs"
make -C "$root/mpfr" install
configure_component mpc "$src/mpc-1.3.1" \
    --build="$target" --host="$target" --prefix="$deps" \
    --with-gmp="$deps" --with-mpfr="$deps" \
    --disable-shared --enable-static
make -C "$root/mpc" -j"$jobs"
make -C "$root/mpc" install

echo '[target-sdk 3/6] binutils, Make, NASM, AWK'
rm -rf -- "$dest"
mkdir -p "$stage/bin"
configure_component binutils "$src/binutils-2.47" \
    --build="$target" --host="$target" --target="$target" \
    --prefix="$prefix" --with-sysroot="$prefix/sysroot" \
    --disable-nls --disable-werror --disable-gdb --disable-sim \
    --disable-libdecnumber --disable-multilib
make -C "$root/binutils" -j"$jobs" all-binutils all-gas all-ld
make -C "$root/binutils" DESTDIR="$dest" \
    install-binutils install-gas install-ld
for tool in as ld ar ranlib nm objcopy readelf strip; do
    ln -sf "$tool" "$stage/bin/$target-$tool"
done
base_cflags=$CFLAGS
export CFLAGS="$CFLAGS -DPOSIX"
configure_component make "$src/make-4.4.1" \
    --build="$target" --host="$target" --prefix="$prefix" --disable-nls
make -C "$root/make" -j"$jobs"
make -C "$root/make" DESTDIR="$dest" install
export CFLAGS=$base_cflags
export CFLAGS="$CFLAGS -DPATHSTYLE=1"
configure_component nasm "$src/nasm-3.02" \
    --build="$target" --host="$target" --prefix="$prefix" --disable-nls
make -C "$root/nasm" -j"$jobs"
make -C "$root/nasm" DESTDIR="$dest" install
export CFLAGS=$base_cflags
configure_component mawk "$src/mawk-1.3.4-20260302" \
    --build="$target" --host="$target" --prefix="$prefix"
make -C "$root/mawk" -j"$jobs"
cp "$root/mawk/mawk" "$stage/bin/mawk"
ln -sf mawk "$stage/bin/awk"
mkdir -p "$stage/share/licenses"
cp "$src/mawk-1.3.4-20260302/COPYING" \
    "$stage/share/licenses/mawk-COPYING"

echo '[target-sdk 4/6] GCC C and C++'
# Host tools keep -mstackrealign, while target libgcc needs the normal ABI:
# GCC rejects stack realignment in its __builtin_eh_return unwinder.
target_runtime_cflags='-O2 -g -mno-stackrealign -fno-stack-protector -fno-pie -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L'
configure_component gcc "$src/gcc-16.2.0" \
    CFLAGS_FOR_TARGET="$target_runtime_cflags" \
    CXXFLAGS_FOR_TARGET="$target_runtime_cflags" \
    --build="$target" --host="$target" --target="$target" \
    --prefix="$prefix" --with-sysroot="$prefix/sysroot" \
    --with-build-sysroot="$sysroot" --with-build-time-tools="$seed/bin" \
    --with-native-system-header-dir=/usr/include \
    --with-gmp="$deps" --with-mpfr="$deps" --with-mpc="$deps" \
    --with-newlib --enable-languages=c,c++ --enable-threads=single \
    --disable-bootstrap --disable-shared --enable-static --disable-nls \
    --disable-gcov --disable-libssp --disable-libquadmath --disable-libgomp \
    --disable-libatomic --disable-libstdcxx-threads \
    --disable-libstdcxx-time --disable-libstdcxx-pch \
    --disable-tls --disable-lto --disable-plugin --disable-multilib \
    --disable-libgloss --without-isl --without-zstd
make -C "$root/gcc" -j"$jobs" all-gcc all-target-libgcc
# libstdc++ configure performs link tests with the just-built xgcc.  Give
# that compiler the osx64 startup objects and newlib syscall wrappers now.
sh "$self/install-specs.sh" "$root/gcc/gcc/xgcc" "$root/gcc/gcc/specs"
make -C "$root/gcc" -j"$jobs" all-target-libstdc++-v3
# GCC's unstripped cc1/cc1plus are hundreds of MiB each.  Strip their
# debug sections before install so the target filesystem never copies the
# large temporary images into the release tree.
"$seed/bin/strip" --strip-debug "$root/gcc/gcc/cc1" "$root/gcc/gcc/cc1plus"
make -C "$root/gcc" DESTDIR="$dest" install-gcc \
    install-target-libgcc install-target-libstdc++-v3

echo '[target-sdk 5/6] package runtime'
mkdir -p "$stage/sysroot/usr" "$stage/include/osx64"
cp -R "$sysroot/usr/." "$stage/sysroot/usr/"
cp -R "$repo/usr/newlib/include/." "$stage/include/osx64/"
cp "$deps/lib/libgmp.a" "$deps/lib/libmpfr.a" "$deps/lib/libmpc.a" \
    "$stage/sysroot/usr/lib/"
for library in libstdc++.a libsupc++.a; do
    source_file=
    for candidate in "$stage/$target/lib/$library" \
        "$stage/$target/lib64/$library" "$stage/lib/$library" \
        "$stage/lib64/$library"; do
        if [ -s "$candidate" ]; then source_file=$candidate; break; fi
    done
    [ -n "$source_file" ] || {
        echo "GCC did not install $library" >&2; exit 1;
    }
    cp "$source_file" "$stage/sysroot/usr/lib/$library"
done
sh "$self/install-specs.sh" "$stage/bin/gcc" \
    "$stage/lib/gcc/$target/16.2.0/specs"

echo '[target-sdk 6/6] validate and publish'
for tool in gcc g++ cpp as ld ar ranlib nm objcopy readelf make nasm awk; do
    [ -x "$stage/bin/$tool" ] || { echo "missing native tool: $tool" >&2; exit 1; }
done
for item in sysroot/usr/lib/libc.a sysroot/usr/lib/libstdc++.a \
    lib/gcc/$target/16.2.0/libgcc.a \
    lib/gcc/$target/16.2.0/crtbegin.o \
    include/c++/16.2.0/vector \
    libexec/gcc/$target/16.2.0/cc1 \
    libexec/gcc/$target/16.2.0/cc1plus; do
    [ -s "$stage/$item" ] || { echo "missing native SDK file: $item" >&2; exit 1; }
done
for tool in gcc g++ make mawk; do
    readelf -h "$stage/bin/$tool" >/dev/null || {
        echo "not an ELF tool: $tool" >&2; exit 1;
    }
    if readelf -l "$stage/bin/$tool" | grep -q INTERP; then
        echo "dynamic loader required by native tool: $tool" >&2
        exit 1
    fi
done
mkdir -p "$(dirname "$release")"
candidate="$release.tmp.$$"
rm -rf -- "$candidate"
mv -- "$stage" "$candidate"
rm -rf -- "$release"
mv -- "$candidate" "$release"
printf '%s\n' "$input_key" > "$published_key.tmp.$$"
mv -f -- "$published_key.tmp.$$" "$published_key"
echo "Native SDK ready: $release"
