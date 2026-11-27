#!/bin/sh
# Linux host: bundle this checkout and already patched source trees for osx64.
set -eu
self=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo=$(CDPATH= cd -- "$self/../.." && pwd)
output=${1:-"$repo/target/transfer/osx64-target-sources.tar"}
src="$repo/target/sdk-sources/src"
grub_kit="$repo/target/toolchain/grub/2.16"
for directory in gcc-16.2.0 binutils-2.47 newlib-4.6.0.20260123 \
    gmp-6.3.0 mpfr-4.2.1 mpc-1.3.1 make-4.4.1 nasm-3.02 \
    mawk-1.3.4-20260302; do
    [ -f "$src/$directory/.osx64-source-ready" ] || {
        echo "Missing prepared source: $directory" >&2; exit 2;
    }
done
[ -f "$grub_kit/.ready" ] || {
    echo "Missing host-built GRUB kit marker: $grub_kit/.ready" >&2
    exit 2
}
for file in boot.img bin/grub-mkimage bin/mkcore \
    i386-pc/kernel.img i386-pc/normal.mod; do
    [ -s "$grub_kit/$file" ] || {
        echo "Missing host-built GRUB kit file: $grub_kit/$file" >&2
        exit 2
    }
done
[ "$(wc -c < "$grub_kit/boot.img")" -eq 512 ] || {
    echo "GRUB boot.img must be 512 bytes: $grub_kit/boot.img" >&2
    exit 2
}
mkdir -p "$(dirname "$output")"
temp="$output.tmp.$$"
trap 'rm -f -- "$temp"' EXIT HUP INT TERM
# The target tar deliberately rejects links. Only regular-file links whose
# targets stay within this checkout may be materialized into the bundle.
find "$repo" -path "$repo/.git" -prune -o -path "$repo/target" -prune -o \
    -path "$repo/sdk" -prune -o -type l -print |
while IFS= read -r link; do
    resolved=$(realpath -e -- "$link") || exit 2
    case "$resolved" in
        "$repo"/*) [ -f "$resolved" ] || exit 2 ;;
        *) echo "Link escapes checkout: $link" >&2; exit 2 ;;
    esac
done
find "$src" "$grub_kit" -type l -print |
while IFS= read -r link; do
    resolved=$(realpath -e -- "$link") || exit 2
    case "$resolved" in
        "$repo"/*) [ -f "$resolved" ] || exit 2 ;;
        *) echo "Link escapes checkout: $link" >&2; exit 2 ;;
    esac
done
tar --format=posix --dereference --hard-dereference -cf "$temp" -C "$repo" \
    --exclude='./.git' --exclude='./target' --exclude='./sdk' .
tar --format=posix --dereference --hard-dereference -rf "$temp" -C "$repo" \
    --exclude='*/.git' --exclude='target/sdk-sources/src/grub-2.16' \
    target/sdk-sources/src
tar --format=posix --dereference --hard-dereference -rf "$temp" -C "$repo" \
    target/toolchain/grub/2.16
mv -f -- "$temp" "$output"
echo "Target source bundle: $output"
