#!/bin/sh
# Prepare GRUB's two generated parser files and configure data on the host.
set -eu
self=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo=$(CDPATH= cd -- "$self/../.." && pwd)
source=$repo/target/sdk-sources/src/grub-2.16
output=$repo/target/sdk-sources/generated/grub-2.16

[ -f "$source/.osx64-source-ready" ] || {
    echo 'Prepare GRUB source before its native generators' >&2
    exit 2
}
for tool in bison flex python3; do
    command -v "$tool" >/dev/null 2>&1 || {
        echo "Missing host GRUB source generator: $tool" >&2
        exit 2
    }
done
mkdir -p "$(dirname "$output")"
temp=$(mktemp -d "$(dirname "$output")/.grub-2.16.XXXXXX")
trap 'rm -rf -- "$temp"' EXIT HUP INT TERM
cp "$source/grub-core/script/parser.y" "$temp/parser.y"
cp "$source/grub-core/script/yylex.l" "$temp/yylex.l"
(
    cd "$temp"
    bison -d -p grub_script_yy -b grub_script parser.y
    flex -o grub_script.yy.c --header-file=grub_script.yy.h yylex.l
)
rm -- "$temp/parser.y" "$temp/yylex.l"
PYTHONPATH="$source" python3 -c \
    'import gentpl; print(" ".join(gentpl.GROUPS["pci"]))' \
    > "$temp/platforms-pci.txt"
for file in grub_script.tab.c grub_script.tab.h grub_script.yy.c \
    grub_script.yy.h platforms-pci.txt; do
    [ -s "$temp/$file" ] || {
        echo "GRUB generator made no $file" >&2
        exit 1
    }
done
(
    cd "$source"
    sha256sum grub-core/script/parser.y grub-core/script/yylex.l gentpl.py
) > "$temp/inputs.sha256"
rm -rf -- "$output"
mv -- "$temp" "$output"
trap - EXIT HUP INT TERM
echo "Native GRUB generated sources: $output"
