#!/bin/sh
# Remove debug sections from a staged SDK.
set -eu
tree=$1
sdk_strip=$2
sdk_readelf=$3
export sdk_strip sdk_readelf

find "$tree" -type f -exec sh -c '
    for item do
        case $item in
            *.a)
                "$sdk_strip" --strip-debug "$item" || exit 1
                ;;
            *)
                if "$sdk_readelf" -h "$item" >/dev/null 2>&1; then
                    "$sdk_strip" --strip-debug "$item" || exit 1
                else
                    continue
                fi
                ;;
        esac
        if "$sdk_readelf" -W -S "$item" 2>/dev/null |
           grep -E "[[:space:]]\\.(debug|zdebug)_" >/dev/null; then
            echo "debug section remains: $item" >&2
            exit 1
        fi
    done
' sh {} +
