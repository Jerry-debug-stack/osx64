#!/bin/sh
# Assemble a self-contained BIOS installer from the ordinary OS staging tree,
# a target-native SDK package directory and the matching GRUB BIOS toolkit.
set -eu

if [ "$#" -ne 5 ]; then
    echo "usage: $0 SDK_DIR IMAGE_LAYOUT GRUB_KIT GRUB_HOST_PREFIX OUTPUT_IMAGE" >&2
    exit 2
fi
sdk=$1
base=$2
kit=$3
host_grub=$4
output=$5

test -x "$sdk/bin/gcc"
test -x "$sdk/bin/g++"
test -s "$sdk/sysroot/usr/lib/libc.a"
test -x "$kit/bin/grub-mkimage"
test -x "$kit/bin/mkcore"
test -s "$kit/boot.img"
test -d "$kit/i386-pc"
test -x "$host_grub/bin/grub-mkimage"
test -d "$base/boot"
test -d "$base/system/os/fallback"

repo=$(cd -- "$(dirname -- "$0")/../.." && pwd)
mkdir -p "$repo/target/build" "$(dirname -- "$output")"
work=$(mktemp -d "$repo/target/build/installer.XXXXXX")
trap 'rm -rf -- "$work"' EXIT HUP INT TERM

mkdir -p "$work/boot" "$work/system"
cp -a -- "$base/boot/." "$work/boot/"
cp -a -- "$base/system/." "$work/system/"
mkdir -p "$work/system/opt/osx64-sdk" "$work/system/opt/osx64-grub" \
    "$work/system/local/bin"
cp -a -- "$sdk" "$work/system/opt/osx64-sdk/v2"
cp -a -- "$kit" "$work/system/opt/osx64-grub/2.16"
ln -s v2 "$work/system/opt/osx64-sdk/current"
for tool in gcc g++ cpp as ld ar ranlib nm objcopy readelf make nasm mawk awk; do
    test -x "$sdk/bin/$tool"
    ln -s "/opt/osx64-sdk/current/bin/$tool" "$work/system/local/bin/$tool"
done
ln -s /opt/osx64-sdk/current/bin/gcc "$work/system/local/bin/cc"
ln -s /bin/xinstall "$work/system/local/bin/install"

IMAGE_SIZE_MIB=2048 UNIQUE_SYSTEM_UUID=1 GRUB_HOST_PREFIX="$host_grub" \
    TMPDIR="$work" bash "$repo/makeiso.sh" "$work/boot" "$work/system" "$output"
