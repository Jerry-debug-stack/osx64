# Native development tools

These are optional packages installed separately from the OS release. The
system image and `osctl` user bundle do not carry them.

| Path on osx64 | Content |
| --- | --- |
| `/opt/osx64-sdk/v1/` | Native GCC 16.2.0, binutils, make, nasm, newlib sysroot and libgcc |
| `/opt/osx64-sdk/current` | Symlink to the selected SDK directory, initially `v1` |
| `/usr/local/bin/{gcc,cc,cpp,as,ld,ar,make,nasm,...}` | Symlinks to `/opt/osx64-sdk/current/bin/<tool>` |
| `/usr/include` | Boot-created symlink to `/opt/osx64-sdk/current/sysroot/usr/include` |
| `/opt/osx64-grub/<version>/` | Reserved for a separately built native GRUB image kit: `grub-mkimage`, BIOS modules and `boot.img` must come from one build |
| `/boot/grub/` | GRUB files consumed when booting; separate from the image-building kit |

`/opt` and `/usr/local` are backed by the SYSTEM partition. The paths remain
stable when `/run/os` switches to another OS release. `gcc` is configured with
the absolute target prefix `/opt/osx64-sdk/v1` and sysroot
`/opt/osx64-sdk/v1/sysroot`; changing the SDK version requires rebuilding GCC
for the new prefix. The symlink `current` selects the public command names;
it does not rewrite GCC's built-in sysroot. `<...>` C headers come from the
compiler's built-in headers and that newlib sysroot, without a `-B` flag.

`build-sdk.sh` rebuilds the target-native GCC driver from the external clean
GCC source and cross-build support, then stages it alongside the previously
built prefix-independent tools and runtime. It does not install anything on
the running target. Example, with the current external source tree:

```sh
TOOLCHAIN_SOURCE_ROOT=/home/jerry/Develop/osdev/toolchain-src \
NATIVE_SUPPORT_ROOT=/home/jerry/Develop/osdev/toolchain-src/native-final-20261123 \
NATIVE_BUILD_ROOT=/home/jerry/Develop/osdev/toolchain-src/native-sdk-v1-build \
SDK_STAGING_ROOT=/home/jerry/Develop/osdev/toolchain-src/native-sdk-v1-package \
    toolchain/native/build-sdk.sh
```

The staged package root is `SDK_STAGING_ROOT/opt/osx64-sdk/v1`, and the script
also produces `NATIVE_BUILD_ROOT/sdk-v1.tar`. The transport archive contains
only regular files and directories so the current `tarx` can unpack it. On
the target, after transferring that archive:

```sh
mkdir /opt/osx64-sdk
mkdir /opt/osx64-sdk/v1
tarx /root/sdk-v1.tar /opt/osx64-sdk/v1
ln -s v1 /opt/osx64-sdk/current
ln -s /opt/osx64-sdk/current/bin/gcc /usr/local/bin/gcc
ln -s /opt/osx64-sdk/current/bin/gcc /usr/local/bin/cc
ln -s /opt/osx64-sdk/current/bin/as /usr/local/bin/as
ln -s /opt/osx64-sdk/current/bin/ld /usr/local/bin/ld
ln -s /opt/osx64-sdk/current/bin/make /usr/local/bin/make
ln -s /opt/osx64-sdk/current/bin/nasm /usr/local/bin/nasm
```

The other binutils can be invoked by their full SDK paths or linked into
`/usr/local/bin` as needed. A native GRUB image kit has not yet been built;
the host-side `makeiso.sh` continues to use the host GRUB utilities.
