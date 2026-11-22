#!/bin/sh
set -eu
SELF=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$SELF/.." && pwd)
OUT=${TMPDIR:-/tmp}/osx64-keymap-test.$$
trap 'rm -f "$OUT"' EXIT
cc -std=c99 -Wall -Wextra -I"$ROOT/include" \
    "$SELF/keymap_test.c" "$ROOT/src/console/keymap.c" -o "$OUT"
"$OUT"
