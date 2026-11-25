#!/bin/sh
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
SDK_TARGET_LANG=c++
export SDK_TARGET_LANG
exec "$here/sdk-target-cc.sh" "$@"
