#!/bin/sh
# Source from a component build recipe. The recipe owns cleanup and configure;
# these functions only record the expanded configuration inputs.

config_state_write() (
    dir=$1
    shift
    mkdir -p "$dir"
    printf '%s\n' "$@" > "$dir/configusing.tmp"
    mv -f -- "$dir/configusing.tmp" "$dir/configusing"
)

config_state_current() {
    # The generated Makefile may live outside the state directory when a
    # component replaces its whole object tree on a configuration change.
    makefile=${2:-"$1/Makefile"}
    [ -f "$makefile" ] && [ -f "$1/ConfigCache" ] &&
        cmp -s "$1/configusing" "$1/ConfigCache"
}

config_state_save() {
    cp -- "$1/configusing" "$1/ConfigCache.tmp"
    mv -f -- "$1/ConfigCache.tmp" "$1/ConfigCache"
}
