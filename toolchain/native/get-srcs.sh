#!/bin/sh
# Prepare pinned upstream SDK sources on the development host.
set -eu

self=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo=$(CDPATH= cd -- "$self/../.." && pwd)
cache=${SRC_CACHE_DIR:-"$repo/target/sdk-sources/downloads"}
work=${SRC_WORK_DIR:-"$repo/target/sdk-sources/src"}
packages=${SRC_PACKAGES:-"gcc binutils newlib gmp mpfr mpc make nasm"}
manifest="$self/sources.tsv"
mkdir -p "$cache" "$work"

for name in $packages; do
    case $name in *[!a-z0-9_-]*|'') echo "invalid package: $name" >&2; exit 2;; esac
    row=$(awk -F '|' -v name="$name" '$1 == name { print; found++ } END { if (found != 1) exit 1 }' "$manifest") || {
        echo "unknown or duplicate source: $name" >&2; exit 2;
    }
    IFS='|' read -r item archive hash url patch_file source_dir <<EOF
$row
EOF
    source_dir=${source_dir:-${archive%.tar.*}}
    case $source_dir in *[!a-zA-Z0-9._-]*|''|.|..) echo "invalid source directory: $source_dir" >&2; exit 2;; esac
    archive_path="$cache/$archive"
    dest="$work/$source_dir"
    patch_digest=-
    if [ "$patch_file" != - ]; then
        patch_digest=$(sha256sum "$self/$patch_file" | awk '{ print $1 }')
    fi
    marker="$hash $patch_digest"
    if [ ! -f "$archive_path" ]; then
        command -v curl >/dev/null || { echo 'curl is required to fetch missing archives' >&2; exit 2; }
        temp=$(mktemp "$cache/.download.XXXXXX")
        if ! curl --fail --location --retry 3 --output "$temp" "$url"; then
            rm -f "$temp"; exit 1
        fi
        if ! printf '%s  %s\n' "$hash" "$temp" | sha256sum -c -; then
            rm -f "$temp"; exit 1
        fi
        mv "$temp" "$archive_path"
    fi
    printf '%s  %s\n' "$hash" "$archive_path" | sha256sum -c - >/dev/null
    if [ -d "$dest" ]; then
        if [ -f "$dest/.osx64-source-ready" ] &&
           [ "$(cat "$dest/.osx64-source-ready")" = "$marker" ]; then
            echo "ready: $dest"
            continue
        fi
        echo "source directory exists without matching marker: $dest" >&2
        exit 1
    fi
    temp=$(mktemp -d "$work/.extract.XXXXXX")
    if ! tar -xf "$archive_path" -C "$temp"; then
        rm -rf "$temp"; exit 1
    fi
    if [ ! -d "$temp/$source_dir" ]; then
        echo "unexpected archive root: $archive" >&2
        rm -rf "$temp"; exit 1
    fi
    if [ "$patch_file" != - ]; then
        if ! patch --batch --forward -p1 -d "$temp/$source_dir" < "$self/$patch_file"; then
            rm -rf "$temp"; exit 1
        fi
    fi
    printf '%s\n' "$marker" > "$temp/$source_dir/.osx64-source-ready"
    mv "$temp/$source_dir" "$dest"
    rmdir "$temp"
    echo "prepared: $dest"
done
