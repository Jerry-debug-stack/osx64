#!/bin/sh
# Cross compiler adapter for osx64-targeted packages built on Linux.
set -eu
: "${SDK_CROSS_PREFIX:?}"
: "${SDK_BUILD_SYSROOT:?}"
lib="$SDK_BUILD_SYSROOT/usr/lib"
case ${SDK_TARGET_LANG:-c} in
    c) compiler="${SDK_CROSS_PREFIX}-gcc"; cxx= ;;
    c++) compiler="${SDK_CROSS_PREFIX}-g++"; cxx='-lstdc++ -lsupc++' ;;
    *) exit 2 ;;
esac
compile=0
for arg do
    case $arg in -c|-S|-E|-M|-MM|-fsyntax-only) compile=1;; esac
done
if [ "$compile" -eq 1 ]; then
    exec "$compiler" -D__osx64__ -fno-pie \
        -fno-stack-protector -mstackrealign "$@"
fi
if [ "${SDK_CONFIGURE:-0}" = 1 ]; then
    # Autoconf can link an intentionally main-less probe. Do not add crt0.
    # Keep the syscall adapter: probes may call open(), close(), etc.
    # Deliberate splitting: cxx is a fixed list of library switches.
    exec "$compiler" -D__osx64__ -static -no-pie \
        -nostdlib -Wl,-e,0 "$@" "$lib/syscalls.o" "$lib/sysapi.o" \
        -L"${SDK_TARGET_DEPS:?}/lib" -L"$lib" \
        -Wl,--start-group $cxx -lm -lc -lgcc -Wl,--end-group
fi
crtbegin=$("$compiler" -print-file-name=crtbegin.o)
crtend=$("$compiler" -print-file-name=crtend.o)
exec "$compiler" -D__osx64__ -static -no-pie \
    -nostdlib -Wl,--build-id=none -Wl,-e,_user_start \
    "$lib/crt0.o" "$lib/crti.o" "$crtbegin" "$@" \
    "$lib/syscalls.o" "$lib/sysapi.o" \
    -L"${SDK_TARGET_DEPS:?}/lib" -L"$lib" \
    -Wl,--start-group $cxx -lm -lc -lgcc -Wl,--end-group \
    "$crtend" "$lib/crtn.o"
