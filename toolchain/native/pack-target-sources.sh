#!/bin/sh
# Linux host: bundle this checkout and already patched source trees for osx64.
set -eu
self=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo=$(CDPATH= cd -- "$self/../.." && pwd)
output=${1:-"$repo/target/transfer/osx64-target-sources.tar"}
src="$repo/target/sdk-sources/src"
for directory in gcc-16.2.0 binutils-2.47 newlib-4.6.0.20260123 \
    gmp-6.3.0 mpfr-4.2.1 mpc-1.3.1 make-4.4.1 nasm-3.02 \
    mawk-1.3.4-20260302 grub-2.16; do
    [ -f "$src/$directory/.osx64-source-ready" ] || {
        echo "Missing prepared source: $directory" >&2; exit 2;
    }
done
mkdir -p "$(dirname "$output")"
temp="$output.tmp.$$"
trap 'rm -f -- "$temp"' EXIT HUP INT TERM
tar --format=posix -cf "$temp" -C "$repo" \
    --exclude='./.git' --exclude='./target' --exclude='./sdk' .
tar --format=posix -rf "$temp" -C "$repo" \
    --exclude='*/.git' target/sdk-sources/src
mv -f -- "$temp" "$output"
echo "Target source bundle: $output"
