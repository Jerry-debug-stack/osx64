#!/bin/sh
set -eu
: "${OSX_VENDOR_BUILD_DIR:?}"
: "${OSX_VENDOR_OUTPUT:?}"
archive=$OSX_SRC_ROOT/usr/xzdec/vendor/xz-5.8.1.tar.xz
expected=0b54f79df85912504de0b14aec7971e3f964491af1812d83447005807513cd9e
actual=$(sha256sum "$archive" | cut -d ' ' -f 1)
[ "$actual" = "$expected" ] || { echo "xz source hash mismatch" >&2; exit 1; }
case "$OSX_VENDOR_BUILD_DIR" in
  "$OSX_SRC_ROOT"/target/build/*) ;;
  *) echo "xz build directory must be under target/build" >&2; exit 1;;
esac
rm -rf -- "$OSX_VENDOR_BUILD_DIR"
mkdir -p "$OSX_VENDOR_BUILD_DIR"
tar -xJf "$archive" -C "$OSX_VENDOR_BUILD_DIR"
mkdir -p "$OSX_VENDOR_BUILD_DIR/build"
cd "$OSX_VENDOR_BUILD_DIR/build"
build=x86_64-pc-linux-gnu
[ "${OSX_NATIVE_BUILD:-0}" = 1 ] && build=x86_64-elf
CONFIG_SITE="$OSX_SRC_ROOT/usr/xzdec/config.site" \
  "$OSX_VENDOR_BUILD_DIR/xz-5.8.1/configure" \
  --host=x86_64-elf --build="$build" \
  --disable-shared --disable-nls --disable-doc --disable-xz \
  --enable-xzdec --disable-lzmadec --disable-threads --enable-small \
  CC="$OSX_SRC_ROOT/toolchain/native/target-cc.sh" AR=ar RANLIB=ranlib \
  > configure.log 2>&1 || { tail -40 configure.log >&2; exit 1; }
make -j4 all > build.log 2>&1 || { tail -60 build.log >&2; exit 1; }
mkdir -p "$(dirname "$OSX_VENDOR_OUTPUT")"
cp src/xzdec/xzdec "$OSX_VENDOR_OUTPUT"
