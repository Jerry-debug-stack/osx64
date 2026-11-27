#!/bin/sh
# Entry point used only by a running osx64 installation.
set -eu
self=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo=$(CDPATH= cd -- "$self/../.." && pwd)
mode=${1:-}

if [ "$(uname -s)" != osx64 ]; then
    echo 'target-sdk and target-stage must run on osx64' >&2
    exit 2
fi
seed=${TARGET_SDK_SEED:-/opt/osx64-sdk/current}
[ -x "$seed/bin/gcc" ] && [ -x "$seed/bin/g++" ] &&
    [ -x "$seed/bin/awk" ] || {
    echo "Incomplete seed SDK: $seed (gcc, g++, awk required)" >&2
    exit 2
}
export PATH="$seed/bin:/usr/local/bin:/bin:/usr/bin"
export SHELL=/bin/sh
export OSX_NATIVE_BUILD=1

for tool in make nasm ld ar ranlib sha256sum sed grep find sort \
    tar patch cp mv rm mkdir ln mktemp awk; do
    command -v "$tool" >/dev/null 2>&1 || {
        echo "Missing target build command: $tool" >&2
        exit 2
    }
done
mkdir -p "$repo/target/build"
probe=$(mktemp "$repo/target/build/.seed-probe.XXXXXX")
trap 'rm -f -- "$probe"' EXIT HUP INT TERM
rm -f -- "$probe"
printf 'int main(void) { return 0; }\n' | gcc -x c - -o "$probe"
"$probe"
awk 'BEGIN { exit 0 }'

case $mode in
    sdk)
        : "${SDK_USER_OBJ_DIR:?make target-sdk must supply SDK_USER_OBJ_DIR}"
        sh "$self/build-native-sdk.sh"
        sh "$repo/toolchain/grub/build-native-kit.sh"
        ;;
    grub)
        sh "$repo/toolchain/grub/build-native-kit.sh"
        ;;
    stage)
        [ "$#" -eq 2 ] || { echo 'target-stage needs the stage target' >&2; exit 2; }
        cd "$repo"
        make "$2"
        ;;
    *)
        echo 'usage: build-on-target.sh sdk | grub | stage IMAGE_LAYOUT_READY' >&2
        exit 2
        ;;
esac
