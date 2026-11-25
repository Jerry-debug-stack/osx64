#!/bin/sh
set -eu
: "${OSX_VENDOR_BUILD_DIR:?}"
: "${OSX_VENDOR_OUTPUT:?}"
archive=$OSX_SRC_ROOT/usr/patch/vendor/patch-2.8.tar.xz
expected=f87cee69eec2b4fcbf60a396b030ad6aa3415f192aa5f7ee84cad5e11f7f5ae3
actual=$(sha256sum "$archive" | cut -d ' ' -f 1)
[ "$actual" = "$expected" ] || { echo "patch source hash mismatch" >&2; exit 1; }
case "$OSX_VENDOR_BUILD_DIR" in
  "$OSX_SRC_ROOT"/target/build/*) ;;
  *) echo "patch build directory must be under target/build" >&2; exit 1;;
esac
rm -rf -- "$OSX_VENDOR_BUILD_DIR"
mkdir -p "$OSX_VENDOR_BUILD_DIR"
tar -xJf "$archive" -C "$OSX_VENDOR_BUILD_DIR"
cd "$OSX_VENDOR_BUILD_DIR/patch-2.8"
patch -s -p1 < "$OSX_SRC_ROOT/usr/patch/osx64.patch"
mkdir -p "$OSX_VENDOR_BUILD_DIR/build"
cd "$OSX_VENDOR_BUILD_DIR/build"
build=x86_64-pc-linux-gnu
[ "${OSX_NATIVE_BUILD:-0}" = 1 ] && build=x86_64-elf
CONFIG_SITE="$OSX_SRC_ROOT/usr/patch/config.site" \
  CFLAGS='-O2 -U__linux__ -U__linux -Ulinux' \
  "$OSX_VENDOR_BUILD_DIR/patch-2.8/configure" \
  --host=x86_64-elf --build="$build" \
  CC="$OSX_SRC_ROOT/toolchain/native/target-cc.sh" AR=ar RANLIB=ranlib \
  > configure.log 2>&1 || { tail -40 configure.log >&2; exit 1; }
make -j4 all > build.log 2>&1 || { tail -60 build.log >&2; exit 1; }
mkdir -p "$(dirname "$OSX_VENDOR_OUTPUT")"
cp src/patch "$OSX_VENDOR_OUTPUT"
