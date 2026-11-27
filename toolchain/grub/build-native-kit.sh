#!/bin/sh
# Build GRUB's i386-pc BIOS kit on a running osx64 from prepared sources.
set -eu
self=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo=$(CDPATH= cd -- "$self/../.." && pwd)
. "$repo/toolchain/native/config-state.sh"
source=$repo/target/sdk-sources/src/grub-2.16
generated=$repo/target/sdk-sources/generated/grub-2.16
build=$repo/target/build/native-grub
state=$repo/target/build/config-native-grub
kit=$repo/sdk/root/opt/osx64-grub/2.16
seed=${TARGET_SDK_SEED:-/opt/osx64-sdk/current}
jobs=${SDK_JOBS:-4}
case $jobs in *[!0-9]*|'') echo 'SDK_JOBS must be positive' >&2; exit 2;; esac
[ "$jobs" -gt 0 ] || { echo 'SDK_JOBS must be positive' >&2; exit 2; }
[ -f "$source/.osx64-source-ready" ] || {
    echo "Missing prepared GRUB source: $source" >&2; exit 2;
}
[ -s "$generated/inputs.sha256" ] || {
    echo "Missing generated GRUB parser: $generated" >&2; exit 2;
}
if ! (cd "$source" && sha256sum -c "$generated/inputs.sha256" >/dev/null); then
    echo 'Generated GRUB sources are stale; rerun prepare-target-sources on the host' >&2
    exit 2
fi
for file in grub_script.tab.c grub_script.tab.h grub_script.yy.c \
    grub_script.yy.h platforms-pci.txt; do
    [ -s "$generated/$file" ] || {
        echo "Missing GRUB generated input: $file" >&2; exit 2;
    }
done
[ -x "$seed/bin/gcc" ] && [ -x "$seed/bin/make" ] || {
    echo "Incomplete target seed SDK: $seed" >&2; exit 2;
}
export PATH="$seed/bin:/bin:/usr/bin"
export MAKEINFO=true PKG_CONFIG=false
export GRUB_GENERATED_DIR="$generated"
export YACC="sh $self/native-generator-check.sh"
export LEX="sh $self/native-generator-check.sh"
export PYTHON="sh $self/native-config-python.sh"
native_cflags='-O2 -mstackrealign -fno-stack-protector -fno-pie -D__osx64__ -U__linux__ -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L -D_POSIX_TIMERS -DSSIZE_MAX=9223372036854775807L'
export CFLAGS="$native_cflags" CXXFLAGS="$native_cflags"
export CPPFLAGS="-I$build/include"
export LDFLAGS='-Wl,--allow-multiple-definition'

config_state_write "$state" \
    "configure.sha256=$(sha256sum "$source/configure" | cut -d ' ' -f1)" \
    "generated.sha256=$(sha256sum "$generated/inputs.sha256" | cut -d ' ' -f1)" \
    "compiler.sha256=$(sha256sum "$seed/bin/gcc" | cut -d ' ' -f1)" \
    "CFLAGS=$CFLAGS CPPFLAGS=$CPPFLAGS LDFLAGS=$LDFLAGS" \
    '--build=x86_64-elf --host=x86_64-elf --target=i386 --with-platform=pc' \
    '--prefix=/opt/osx64-grub/2.16 --disable-werror --disable-nls' \
    '--disable-efiemu --disable-grub-mkfont --disable-grub-mount' \
    '--disable-device-mapper --without-liblzma --without-libzfs'

if ! config_state_current "$state" "$build/Makefile"; then
    rm -rf -- "$build"
    mkdir -p "$build/include/sys"
    cp "$repo/usr/newlib/include/termios.h" "$build/include/sys/termios.h"
    cp "$repo/usr/newlib/include/sys/ioctl.h" "$build/include/sys/ioctl.h"
    echo '[target-sdk GRUB] configure'
    if ! (cd "$build" && "$source/configure" \
        --build=x86_64-elf --host=x86_64-elf --target=i386 \
        --with-platform=pc --prefix=/opt/osx64-grub/2.16 \
        --disable-werror --disable-nls --disable-efiemu \
        --disable-grub-mkfont --disable-grub-mount \
        --disable-device-mapper --without-liblzma --without-libzfs \
        > configure.stdout 2>&1); then
        tail -n 35 "$build/configure.stdout" >&2
        exit 1
    fi
    config_state_save "$state"
fi

install_generated() {
    input=$1
    output=$2
    if [ ! -f "$output" ] || ! cmp -s "$input" "$output"; then
        cp "$input" "$output"
    fi
}
mkdir -p "$build/grub-core" "$build/include/sys"
install_generated "$repo/usr/newlib/include/termios.h" "$build/include/sys/termios.h"
install_generated "$repo/usr/newlib/include/sys/ioctl.h" "$build/include/sys/ioctl.h"
for file in grub_script.tab.c grub_script.tab.h grub_script.yy.c \
    grub_script.yy.h; do
    install_generated "$generated/$file" "$build/$file"
    install_generated "$generated/$file" "$build/grub-core/$file"
done

build_step() {
    name=$1; log=$2; shift 2
    echo "[target-sdk GRUB] $name"
    if ! "$@" > "$log" 2>&1; then
        echo "GRUB $name failed; log: $log" >&2
        grep -n -E 'error:|Error [0-9]|not found|No rule|undefined reference|failed' \
            "$log" | tail -n 25 >&2 || :
        exit 1
    fi
}
build_step gnulib "$build/gnulib.stdout" \
    make -C "$build/grub-core/lib/gnulib" -j"$jobs" all \
    CFLAGS="$native_cflags" CPPFLAGS="$CPPFLAGS" LDFLAGS="$LDFLAGS"
build_step grub-mkimage "$build/mkimage.stdout" \
    make -C "$build" -j"$jobs" grub-mkimage \
    CFLAGS="$native_cflags" CPPFLAGS="$CPPFLAGS" LDFLAGS="$LDFLAGS"
build_step BIOS "$build/bios.stdout" \
    make -C "$build/grub-core" -j"$jobs" \
    CFLAGS="$native_cflags" CPPFLAGS="$CPPFLAGS" LDFLAGS="$LDFLAGS"

for file in grub-mkimage grub-core/boot.img grub-core/diskboot.img \
    grub-core/kernel.img grub-core/normal.mod grub-core/moddep.lst; do
    [ -s "$build/$file" ] || {
        echo "Missing native GRUB output: $file" >&2; exit 1;
    }
done
[ "$(wc -c < "$build/grub-core/boot.img")" -eq 512 ] || {
    echo 'GRUB boot.img must occupy one sector' >&2; exit 1;
}

key=$(sha256sum "$build/grub-mkimage" "$build/grub-core/"*.img \
    "$build/grub-core/"*.mod "$build/grub-core/"*.lst \
    "$repo/toolchain/native/grub-mkcore.c" "$self/build-native-kit.sh" |
    sha256sum | cut -d ' ' -f1)
if [ -f "$build/.packaged-key" ] && [ "$(cat "$build/.packaged-key")" = "$key" ] &&
   [ -s "$kit/boot.img" ] && [ -x "$kit/bin/grub-mkimage" ]; then
    echo "Native GRUB kit up to date: $kit"
    exit 0
fi
candidate="$kit.tmp.$$"
rm -rf -- "$candidate"
mkdir -p "$candidate/bin" "$candidate/i386-pc"
for file in "$build/grub-core/"*.img "$build/grub-core/"*.mod \
    "$build/grub-core/"*.lst; do
    [ -f "$file" ] || continue
    cp "$file" "$candidate/i386-pc/"
done
cp "$build/grub-core/boot.img" "$candidate/boot.img"
cp "$build/grub-mkimage" "$candidate/bin/grub-mkimage"
"$seed/bin/strip" --strip-debug "$candidate/bin/grub-mkimage"
gcc $native_cflags -o "$candidate/bin/mkcore" \
    "$repo/toolchain/native/grub-mkcore.c"
"$seed/bin/strip" --strip-debug "$candidate/bin/mkcore"
cp "$source/COPYING" "$candidate/COPYING"
printf 'GRUB 2.16 BIOS kit built on osx64 from prepared source\n' \
    > "$candidate/MANIFEST"
"$candidate/bin/grub-mkimage" --version >/dev/null
"$candidate/bin/grub-mkimage" -O i386-pc -d "$candidate/i386-pc" \
    -p /grub -o "$build/probe-core.img" \
    biosdisk part_msdos ext2 search search_fs_uuid normal configfile multiboot all_video
[ -s "$build/probe-core.img" ] || {
    echo 'Native grub-mkimage did not create core.img' >&2; exit 1;
}
core_bytes=$(wc -c < "$build/probe-core.img")
[ "$core_bytes" -le 1048064 ] || {
    echo "Native GRUB core.img exceeds the 1 MiB embedding gap: $core_bytes" >&2
    exit 1
}
echo "Native GRUB core.img probe: $core_bytes bytes"
touch "$candidate/.ready"
rm -rf -- "$kit"
mkdir -p "$(dirname "$kit")"
mv -- "$candidate" "$kit"
printf '%s\n' "$key" > "$build/.packaged-key.tmp.$$"
mv -f -- "$build/.packaged-key.tmp.$$" "$build/.packaged-key"
echo "Native GRUB kit ready: $kit"
