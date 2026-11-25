#!/bin/sh
# Make the native GCC default link use the same osx64 runtime as the builder.
set -eu
if [ "$#" -ne 2 ]; then
    echo 'usage: install-specs.sh CROSS_GCC OUTPUT_SPECS' >&2
    exit 2
fi
cross=$1
output=$2
mkdir -p "$(dirname "$output")"
"$cross" -dumpspecs | awk '
    /^\*startfile:$/ {
        print
        getline
        print "%{!shared:crt0.o%s crti.o%s crtbegin.o%s}"
        next
    }
    /^\*endfile:$/ {
        print
        getline
        print "%{!shared:crtend.o%s crtn.o%s}"
        next
    }
    /^\*lib:$/ {
        print
        getline
        print "%{!shared:syscalls.o%s sysapi.o%s -lm -lc}"
        next
    }
    { print }
' > "$output.tmp"
mv -- "$output.tmp" "$output"
