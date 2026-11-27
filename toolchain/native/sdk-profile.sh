#!/bin/sh
# Shared SDK build policy.  Build/host triples, sysroots and install prefixes
# belong to each entry point; target ABI and feature choices belong here.

sdk_host_cflags='-O2'
sdk_host_cxxflags='-O2'
sdk_target_cflags='-std=gnu11 -O2 -mstackrealign -fno-stack-protector -fno-pie -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L'
sdk_target_cxxflags='-O2 -mstackrealign -fno-stack-protector -fno-pie -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L'
sdk_runtime_cflags='-O2 -mno-stackrealign -fno-stack-protector -fno-pie -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L'

# These fixed strings contain only whitespace-separated configure switches.
sdk_binutils_options='--disable-nls --disable-werror --disable-gdb --disable-sim --disable-libdecnumber --disable-multilib'
sdk_gcc_options='--with-newlib --enable-languages=c,c++ --enable-threads=single --disable-bootstrap --disable-shared --enable-static --disable-nls --disable-gcov --disable-libssp --disable-libquadmath --disable-libgomp --disable-libatomic --disable-libstdcxx-threads --disable-libstdcxx-time --disable-libstdcxx-pch --disable-tls --disable-lto --disable-plugin --disable-multilib --disable-libgloss --without-isl --without-zstd'
