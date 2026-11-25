# Native development tools

For the on-target build plan covering GCC, binutils, runtimes and SDK tools,
see [FULL-SDK-BUILD.md](FULL-SDK-BUILD.md).
The pinned source versions, hashes, osx64 newlib patch and the explicit
host-side `make get_srcs` workflow are in [SOURCES.md](SOURCES.md).

These are optional packages installed separately from the OS release. The
system image and `osctl` user bundle do not carry them.

| Path on osx64 | Content |
| --- | --- |
| `/opt/osx64-sdk/v1/` | Existing C-only native GCC 16.2.0 SDK |
| `/opt/osx64-sdk/v2/` | C/C++ native GCC 16.2.0 SDK, including `g++`, `cc1plus`, C++ headers and static libraries |
| `/opt/osx64-sdk/current` | Symlink to the selected installed SDK directory |
| `/usr/local/bin/{gcc,cc,cpp,as,ld,ar,make,nasm,...}` | Symlinks to `/opt/osx64-sdk/current/bin/<tool>` |
| `/usr/include` | Boot-created symlink to `/opt/osx64-sdk/current/sysroot/usr/include` |
| `/opt/osx64-grub/2.16/` | Separately built native GRUB BIOS image kit: `grub-mkimage`, BIOS modules and `boot.img` from one build |
| `/boot/grub/` | GRUB files consumed when booting; separate from the image-building kit |

`/opt` and `/usr/local` are backed by the SYSTEM partition. The paths remain
stable when `/run/os` switches to another OS release. Each `gcc` is configured
with its absolute target prefix and matching `sysroot`; changing the SDK version requires rebuilding GCC
for the new prefix. The symlink `current` selects the public command names;
it does not rewrite GCC's built-in sysroot. `<...>` C headers come from the
compiler's built-in headers and that newlib sysroot, without a `-B` flag.

`build-sdk.sh` is the older **Linux-host cross-build** path. It still reads
the external `toolchain-src/src/gcc-clean` tree and support outputs. It is
separate from `make get_srcs` and from the 8570p self-build plan; it does not
install anything on the running target. Example with the existing external
support tree:

```sh
TOOLCHAIN_SOURCE_ROOT=/home/jerry/Develop/osdev/toolchain-src \
NATIVE_SUPPORT_ROOT=/home/jerry/Develop/osdev/toolchain-src/native-final-20261123 \
NATIVE_BUILD_ROOT=/home/jerry/Develop/osdev/toolchain-src/work/sdk-v2-build \
SDK_STAGING_ROOT=/home/jerry/Develop/osdev/toolchain-src/work/sdk-v2-package \
SDK_VERSION=v2 SDK_LANGUAGES=c,c++ \
    toolchain/native/build-sdk.sh
```

The staged package root is `SDK_STAGING_ROOT/opt/osx64-sdk/v2`, and the script
also produces `NATIVE_BUILD_ROOT/sdk-v2.tar`. The transport archive contains
only regular files and directories so the current `tarx` can unpack it. On
the target, after transferring that archive (installing v2 is a separate action):

```sh
mkdir /opt/osx64-sdk
mkdir /opt/osx64-sdk/v2
tarx /root/sdk-v2.tar /opt/osx64-sdk/v2
rm /opt/osx64-sdk/current
ln -s v2 /opt/osx64-sdk/current
ln -s /opt/osx64-sdk/current/bin/gcc /usr/local/bin/gcc
ln -s /opt/osx64-sdk/current/bin/gcc /usr/local/bin/cc
ln -s /opt/osx64-sdk/current/bin/g++ /usr/local/bin/g++
ln -s /opt/osx64-sdk/current/bin/as /usr/local/bin/as
ln -s /opt/osx64-sdk/current/bin/ld /usr/local/bin/ld
ln -s /opt/osx64-sdk/current/bin/make /usr/local/bin/make
ln -s /opt/osx64-sdk/current/bin/nasm /usr/local/bin/nasm
```

The other binutils can be invoked by their full SDK paths or linked into
`/usr/local/bin` as needed. The reproducible GRUB 2.16 BIOS toolkit now has
its own optional [`../grub/README.md`](../grub/README.md) build. The earlier
kit at `../toolchain-src/grub-kit/2.16` is an experimental external artifact;
it has not been installed on the target. `grub-mkcore.c` remains the versioned
source of its `mkcore` wrapper. Normal `make all` still uses host-installed
GRUB; `make image-grub-kit` uses the source-built matching host kit.

The v2 package was tested in a disposable KVM guest: native `g++` compiled and
linked a program using `<vector>`, and the resulting program printed
`NATIVE_CPP_OK 42`. This test mounted the staged package on a second virtual
disk; v2 has not been installed on the 8570p.
