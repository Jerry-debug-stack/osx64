#!/bin/sh
# Prepare pinned upstream SDK sources on the development host.
set -eu

self=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo=$(CDPATH= cd -- "$self/../.." && pwd)
cache=${SRC_CACHE_DIR:-"$repo/target/sdk-sources/downloads"}
work=${SRC_WORK_DIR:-"$repo/target/sdk-sources/src"}
packages=${SRC_PACKAGES:-"gcc binutils newlib gmp mpfr mpc make nasm mawk"}
manifest="$self/sources.tsv"
init_existing=${SRC_INIT_GIT_EXISTING:-0}
case $init_existing in 0|1) ;; *) echo 'SRC_INIT_GIT_EXISTING must be 0 or 1' >&2; exit 2;; esac
mkdir -p "$cache" "$work"

init_git_baseline() (
    source_dir=$1
    archive_name=$2
    archive_hash=$3
    git -C "$source_dir" init -q || return
    printf '%s\n' '.osx64-source-ready' >> "$source_dir/.git/info/exclude"
    git -C "$source_dir" add -f -A || return
    git -C "$source_dir" \
        -c user.name='osx64 source import' \
        -c user.email='source-import@osx64.invalid' \
        -c commit.gpgsign=false \
        -c core.hooksPath=/dev/null \
        commit -q -m "Upstream $archive_name (sha256 $archive_hash)"
)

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
    if [ -d "$dest" ]; then
        if [ ! -f "$dest/.osx64-source-ready" ] ||
           [ "$(cat "$dest/.osx64-source-ready")" != "$marker" ]; then
            echo "source directory exists without matching marker: $dest" >&2
            exit 1
        fi
        # A prepared tree needs no archive fetch unless an existing checkout
        # explicitly asks us to reconstruct its original Git baseline.
        if [ "$init_existing" != 1 ] || ! command -v git >/dev/null 2>&1 ||
           [ -e "$dest/.git" ]; then
            echo "ready: $dest"
            continue
        fi
    fi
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
        # Recreate only Git metadata from the verified archive. The prepared
        # tree, including any local edits, is never replaced.
        baseline=$(mktemp -d "$work/.baseline.XXXXXX")
        if ! tar -xf "$archive_path" -C "$baseline" ||
           [ ! -d "$baseline/$source_dir" ] ||
           ! init_git_baseline "$baseline/$source_dir" "$archive" "$hash"; then
            rm -rf -- "$baseline"
            exit 1
        fi
        mv -- "$baseline/$source_dir/.git" "$dest/.git"
        rm -rf -- "$baseline"
        echo "git baseline: $dest"
        echo "ready: $dest"
        continue
    fi
    temp=$(mktemp -d "$work/.extract.XXXXXX")
    if ! tar -xf "$archive_path" -C "$temp"; then
        rm -rf "$temp"; exit 1
    fi
    if [ ! -d "$temp/$source_dir" ]; then
        echo "unexpected archive root: $archive" >&2
        rm -rf "$temp"; exit 1
    fi
    # Keep a clean upstream baseline so local edits and osx64's patch can be
    # reviewed or regenerated with git diff. Git is optional on the host.
    if command -v git >/dev/null 2>&1; then
        if ! init_git_baseline "$temp/$source_dir" "$archive" "$hash"; then
            rm -rf -- "$temp"
            exit 1
        fi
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
