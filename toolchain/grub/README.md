# GRUB 2.16 BIOS toolkit

This optional build produces an i386-pc BIOS toolkit without adding GRUB to
the ordinary `make all` path. Its source is pinned in
[`../native/sources.tsv`](../native/sources.tsv); the osx64 `getprogname`
adaptation is in [`../native/patches/grub-2.16-osx64.patch`](../native/patches/grub-2.16-osx64.patch).

From the repository root:

```sh
SRC_PACKAGES=grub make get_srcs
make grub-kit
make image-grub-kit
```

`make grub-kit` needs the host GCC, NASM, GNU Make, Bison, Flex, Python,
binutils, and the existing newlib build. It builds the BIOS files with host
tools and builds `grub-mkimage` and `mkcore` as static osx64 programs. Outputs
are ignored build artifacts:

```text
target/build/toolchain/grub/host-install/bin/grub-mkimage
target/build/toolchain/grub/host-install/lib/grub/i386-pc/
target/toolchain/grub/2.16/boot.img
target/toolchain/grub/2.16/i386-pc/
target/toolchain/grub/2.16/bin/grub-mkimage
target/toolchain/grub/2.16/bin/mkcore
```

`make image-grub-kit` uses the matching Linux host `grub-mkimage`, BIOS
`boot.img`, and modules to build `hdd-grub.img`. It does not change the normal
`hdd.img`. A host can also select this GRUB build when invoking `makeiso.sh`
directly by setting `GRUB_HOST_PREFIX` to the absolute `host-install` path.

For image creation inside osx64, install the toolkit under
`/opt/osx64-grub/2.16/`. `bin/grub-mkimage` accepts the usual GRUB options;
`bin/mkcore BOOT_UUID [OUTPUT]` is a small wrapper that embeds our BOOT UUID
search and module list. Both programs only create a `core.img` file. Writing
the MBR, the embedding area, the partition table, and the BOOT filesystem is a
separate install step. The `i386-pc` directory is needed while generating the
core; the current BOOT partition uses modules embedded in that core and does
not require all of these files under `/boot/grub`.

The kit is cross-built on the development host **for** osx64. Building
`grub-mkimage`, `boot.img`, and all BIOS modules **on** osx64 itself remains a
separate self-hosting milestone. The cross-built utility has not yet been
revalidated at runtime with this repository-local recipe; the source-built
BIOS `boot.img` and `core.img` have booted the OS in KVM.
