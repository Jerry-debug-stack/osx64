#!/bin/sh
# Linux bootstrap: repository sources -> osx64-native SDK package.
set -eu
self=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo=$(CDPATH= cd -- "$self/../.." && pwd)
. "$self/config-state.sh"
src="$repo/target/sdk-sources/src"
root="$repo/target/build/sdk"
host="$root/host"
sysroot="$root/sysroot"
deps="$root/target-deps"
dest="$root/package"
prefix=/opt/osx64-sdk/v2
stage="$dest$prefix"
target=x86_64-elf
build=$(gcc -dumpmachine)
jobs=${SDK_JOBS:-4}
case $jobs in *[!0-9]*|'') echo 'SDK_JOBS must be positive' >&2; exit 2;; esac
[ "$jobs" -gt 0 ] || exit 2
: "${SDK_USER_OBJ_DIR:?make sdk must supply SDK_USER_OBJ_DIR}"
for pair in gcc:gcc-16.2.0 binutils:binutils-2.47 gmp:gmp-6.3.0 \
    mpfr:mpfr-4.2.1 mpc:mpc-1.3.1 make:make-4.4.1 \
    nasm:nasm-3.02 mawk:mawk-1.3.4-20260302; do
    name=${pair%%:*}; directory=${pair#*:}
    [ -f "$src/$directory/.osx64-source-ready" ] || {
        echo "Missing $name; run make get_srcs" >&2; exit 2;
    }
done
mkdir -p "$root" "$host" "$sysroot/usr" "$deps"
release="$repo/sdk/root$prefix"
input_key=$(sh "$self/sdk-input-key.sh" "$repo" "$src" "$SDK_USER_OBJ_DIR")
published_key="$root/.published-input-key"
if [ -f "$published_key" ] && [ "$(cat "$published_key")" = "$input_key" ] &&
   [ -x "$release/bin/gcc" ] && [ -x "$release/bin/g++" ] &&
   [ -s "$release/sysroot/usr/lib/libc.a" ]; then
    echo "SDK up to date: $release"
    exit 0
fi

configure_component() {
    component=$1; source=$2; shift 2
    obj="$root/$component"; state="$root/config-$component"
    config_state_write "$state" \
        "configure.sha256=$(sha256sum "$source/configure" | cut -d ' ' -f1)" \
        "build=$build target=$target prefix=$prefix" \
        "CC=${CC-} CXX=${CXX-} CFLAGS=${CFLAGS-} CXXFLAGS=${CXXFLAGS-}" \
        "tool.sha256=${SDK_CROSS_HASH-} runtime.sha256=${SDK_RUNTIME_HASH-}" \
        "$@"
    if config_state_current "$state" "$obj/Makefile"; then return; fi
    # Migrate configuration records written before compiler/runtime hashes
    # were tracked. Only the old PATH line and new hash line may differ.
    sed '/^tool.sha256=/d' "$state/configusing" > "$state/configusing.base"
    if [ -f "$obj/Makefile" ] && [ -f "$state/ConfigCache" ] &&
       sed '/^PATH=/d' "$state/ConfigCache" |
       cmp -s - "$state/configusing.base"; then
        config_state_save "$state"; return
    fi
    rm -rf -- "$obj"
    mkdir -p "$obj"
    (cd "$obj" && SDK_CONFIGURE=1 "$source/configure" "$@")
    config_state_save "$state"
}

export PATH="$host/bin:$PATH"
export MAKEINFO=true
unset CC CXX CFLAGS CXXFLAGS || :

echo '[sdk 1/8] host binutils'
configure_component host-binutils "$src/binutils-2.47" \
    --build="$build" --host="$build" --target="$target" \
    --prefix="$host" --disable-nls --disable-werror --disable-gdb \
    --disable-sim --disable-libdecnumber --disable-multilib
make -C "$root/host-binutils" -j"$jobs" all-binutils all-gas all-ld
make -C "$root/host-binutils" install-binutils install-gas install-ld

echo '[sdk 2/8] host cross GCC'
configure_component host-gcc "$src/gcc-16.2.0" \
    --build="$build" --host="$build" --target="$target" \
    --prefix="$host" --with-sysroot="$sysroot" \
    --with-native-system-header-dir=/usr/include \
    --enable-languages=c,c++ --enable-threads=single --with-newlib \
    --disable-bootstrap --disable-multilib --disable-nls --disable-shared \
    --disable-libssp --disable-libquadmath --disable-libgomp \
    --disable-libatomic --disable-gcov --disable-tls --disable-lto \
    --disable-libstdcxx-pch --disable-libstdcxx-time \
    --without-isl --without-zstd
make -C "$root/host-gcc" -j"$jobs" all-gcc
make -C "$root/host-gcc" install-gcc

echo '[sdk 3/8] osx64 runtime and C++ library'
rm -rf -- "$sysroot/usr/include"
mkdir -p "$sysroot/usr/include" "$sysroot/usr/lib"
cp -a "$repo/target/sysroot/newlib/include/." "$sysroot/usr/include/"
# Only headers without include_next can be copied into the base layer.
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
ln -sfn libc.a "$sysroot/usr/lib/libg.a"
make -C "$root/host-gcc" -j"$jobs" all-target-libgcc
make -C "$root/host-gcc" install-target-libgcc
SDK_HEADERS_HASH=$(find "$sysroot/usr/include" -type f | LC_ALL=C sort |
    while IFS= read -r header; do sha256sum "$header"; done | sha256sum | cut -d ' ' -f1)
# Statically linked target tools embed the syscall adapter and libc. A change
# to either must invalidate their object trees even if their own sources did
# not change.
SDK_RUNTIME_HASH=$({ printf '%s\n' "$SDK_HEADERS_HASH";
    sha256sum "$sysroot/usr/lib/crt0.o" "$sysroot/usr/lib/crti.o" \
        "$sysroot/usr/lib/crtn.o" "$sysroot/usr/lib/syscalls.o" \
        "$sysroot/usr/lib/sysapi.o" "$sysroot/usr/lib/libc.a" \
        "$sysroot/usr/lib/libm.a"; } | sha256sum | cut -d ' ' -f1)
export SDK_RUNTIME_HASH
hash_file="$root/host-gcc/.osx64-headers-hash"
if [ -f "$hash_file" ] && [ "$(cat "$hash_file")" != "$SDK_HEADERS_HASH" ]; then
    rm -rf -- "$root/host-gcc/$target/libstdc++-v3"
fi
make -C "$root/host-gcc" -j"$jobs" all-target-libstdc++-v3
make -C "$root/host-gcc" install-target-libstdc++-v3
printf '%s\n' "$SDK_HEADERS_HASH" > "$hash_file"

echo '[sdk 4/8] target GMP, MPFR, MPC'
SDK_CROSS_HASH=$(sha256sum "$host/bin/$target-gcc" \
    "$self/sdk-target-cc.sh" "$self/sdk-target-cxx.sh" | \
    sha256sum | cut -d ' ' -f1)
export SDK_CROSS_HASH
export SDK_CROSS_PREFIX="$host/bin/$target"
export SDK_BUILD_SYSROOT="$sysroot"
export SDK_TARGET_DEPS="$deps"
export CC="$self/sdk-target-cc.sh"
export CXX="$self/sdk-target-cxx.sh"
export CFLAGS='-std=gnu11 -O2 -g -mstackrealign -fno-stack-protector -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L'
export CXXFLAGS='-O2 -g -mstackrealign -fno-stack-protector -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L'
configure_component target-gmp "$src/gmp-6.3.0" \
    --build="$build" --host="$target" --prefix="$deps" \
    --disable-shared --enable-static
make -C "$root/target-gmp" -j"$jobs"
make -C "$root/target-gmp" install
configure_component target-mpfr "$src/mpfr-4.2.1" \
    --build="$build" --host="$target" --prefix="$deps" \
    --with-gmp="$deps" --disable-shared --enable-static
make -C "$root/target-mpfr" -j"$jobs"
make -C "$root/target-mpfr" install
configure_component target-mpc "$src/mpc-1.3.1" \
    --build="$build" --host="$target" --prefix="$deps" \
    --with-gmp="$deps" --with-mpfr="$deps" \
    --disable-shared --enable-static
make -C "$root/target-mpc" -j"$jobs"
make -C "$root/target-mpc" install

echo '[sdk 5/8] native binutils, Make, NASM'
rm -rf -- "$dest"
mkdir -p "$stage"
configure_component target-binutils "$src/binutils-2.47" \
    --build="$build" --host="$target" --target="$target" \
    --prefix="$prefix" --with-sysroot="$prefix/sysroot" \
    --disable-nls --disable-werror --disable-gdb --disable-sim \
    --disable-libdecnumber --disable-multilib
make -C "$root/target-binutils" -j"$jobs" all-binutils all-gas all-ld
make -C "$root/target-binutils" DESTDIR="$dest" \
    install-binutils install-gas install-ld
base_cflags=$CFLAGS
# GNU Make's own fallback declarations are disabled on POSIX targets.
export CFLAGS="$CFLAGS -DPOSIX"
configure_component target-make "$src/make-4.4.1" \
    --build="$build" --host="$target" --prefix="$prefix" --disable-nls
make -C "$root/target-make" -j"$jobs"
make -C "$root/target-make" DESTDIR="$dest" install
export CFLAGS=$base_cflags
base_cflags=$CFLAGS
# osx64 uses Unix slash paths; NASM cannot infer that from x86_64-elf.
export CFLAGS="$CFLAGS -DPATHSTYLE=1"
configure_component target-nasm "$src/nasm-3.02" \
    --build="$build" --host="$target" --prefix="$prefix" --disable-nls
make -C "$root/target-nasm" -j"$jobs"
make -C "$root/target-nasm" DESTDIR="$dest" install
export CFLAGS=$base_cflags
configure_component target-mawk "$src/mawk-1.3.4-20260302" \
    --build="$build" --host="$target" --prefix="$prefix"
make -C "$root/target-mawk" -j"$jobs" all
cp "$root/target-mawk/mawk" "$stage/bin/mawk"
ln -sfn mawk "$stage/bin/awk"
mkdir -p "$stage/share/licenses"
cp "$src/mawk-1.3.4-20260302/COPYING" \
    "$stage/share/licenses/mawk-COPYING"

echo '[sdk 6/8] native GCC'
configure_component target-gcc "$src/gcc-16.2.0" \
    --build="$build" --host="$target" --target="$target" \
    --prefix="$prefix" --with-sysroot="$prefix/sysroot" \
    --with-build-sysroot="$sysroot" --with-build-time-tools="$host/bin" \
    --with-native-system-header-dir=/usr/include \
    --with-gmp="$deps" --with-mpfr="$deps" --with-mpc="$deps" \
    --with-newlib --enable-languages=c,c++ --enable-threads=single \
    --disable-bootstrap --disable-shared --enable-static --disable-nls \
    --disable-gcov --disable-libssp --disable-libquadmath --disable-libgomp \
    --disable-libatomic --disable-libstdcxx-threads \
    --disable-libstdcxx-time --disable-libstdcxx-pch \
    --disable-tls --disable-lto --disable-plugin --disable-multilib \
    --disable-libgloss --without-isl --without-zstd
make -C "$root/target-gcc" -j"$jobs" all-gcc
make -C "$root/target-gcc" DESTDIR="$dest" install-gcc

echo '[sdk 7/8] package runtime'
mkdir -p "$stage/sysroot/usr" "$stage/include/osx64" \
    "$stage/lib/gcc/$target/16.2.0" "$stage/include/c++"
for tool in as ld ar ranlib nm objcopy readelf strip; do
    ln -sfn "$tool" "$stage/bin/$target-$tool"
done
cp -a "$sysroot/usr/." "$stage/sysroot/usr/"
cp -a "$repo/usr/newlib/include/." "$stage/include/osx64/"
cp "$deps/lib/libgmp.a" "$deps/lib/libmpfr.a" "$deps/lib/libmpc.a" \
    "$stage/sysroot/usr/lib/"
cp "$host/lib/gcc/$target/16.2.0/libgcc.a" \
    "$stage/lib/gcc/$target/16.2.0/"
cp "$host/lib/gcc/$target/16.2.0/crtbegin.o" \
   "$host/lib/gcc/$target/16.2.0/crtend.o" \
   "$stage/lib/gcc/$target/16.2.0/"
sh "$self/install-specs.sh" "$host/bin/$target-gcc" \
   "$stage/lib/gcc/$target/16.2.0/specs"
cp "$host/$target/lib/libstdc++.a" "$host/$target/lib/libsupc++.a" \
    "$stage/sysroot/usr/lib/"
cp -a "$host/$target/include/c++/16.2.0" "$stage/include/c++/"

echo '[sdk 8/8] validate and publish'
for tool in gcc g++ cpp as ld ar ranlib nm objcopy readelf make nasm mawk awk; do
    test -x "$stage/bin/$tool" || { echo "missing SDK tool: $tool" >&2; exit 1; }
    readelf -l "$stage/bin/$tool" | grep -q INTERP && {
        echo "host dynamic loader in SDK tool: $tool" >&2; exit 1;
    }
done
for item in sysroot/usr/lib/libc.a sysroot/usr/lib/libm.a \
    sysroot/usr/lib/libstdc++.a lib/gcc/$target/16.2.0/libgcc.a \
    libexec/gcc/$target/16.2.0/cc1 \
    libexec/gcc/$target/16.2.0/cc1plus; do
    test -s "$stage/$item" || { echo "missing SDK file: $item" >&2; exit 1; }
done
find "$stage/bin" "$stage/libexec" -type f -exec sh -c '
    for item do case $(file -b "$item") in ELF*) strip --strip-debug "$item";; esac; done
' sh {} +
mkdir -p "$(dirname "$release")"
candidate="$release.tmp.$$"
rm -rf -- "$candidate"
cp -a -- "$stage" "$candidate"
rm -rf -- "$release"
mv -- "$candidate" "$release"
printf '%s\n' "$input_key" > "$published_key.tmp.$$"
mv -f -- "$published_key.tmp.$$" "$published_key"
echo "SDK ready: $release"
