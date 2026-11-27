# GRUB 2.16 BIOS toolkit

For the disk layout and 8570p source-copy, on-target build, second-USB
installation sequence, see [the installation docs](../../docs/install/README.md).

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
This image receives a fresh SYSTEM filesystem UUID, and its private GRUB menu
is updated to match. It can therefore be tested with the installed AHCI disk
still connected without reusing that disk's root UUID.

## Where the build artifacts go

The authoritative disk sector, filesystem and runtime paths are in
[the installation layout](../../docs/install/disk-layout.md). The following
distinction matters when installing the GRUB toolkit itself:

`target/build/toolchain/grub/host-install/` is a host build dependency, not a
directory to copy onto BOOT. `target/toolchain/grub/2.16/` is the optional
osx64 install toolkit.

The plain boot test needs only the disk image; it does not need the GRUB
build toolkit installed on the USB drive. To make the running system capable
of generating another BIOS `core.img`, install the toolkit at
`/opt/osx64-grub/2.16/` on its SYSTEM
partition. `mkcore` has that absolute path compiled in.

## First real-machine USB boot test

Run `make image-grub-kit` on the development host. The output is
`target/images/<build-config>/<preset>/hdd-grub.img`, a 512 MiB raw BIOS/MBR
disk image, not an ISO file. This is a standalone OS boot test image; it does
not contain the optional SDK or GRUB installation toolkit described in
[installer stage 1](../../docs/install/01-installer-image.md). After identifying the disposable USB disk by
size, model and serial number, write the entire image to the **whole disk**,
not to partition 1. For example, on a Linux host, with `DEVICE` set to the
verified USB disk path and all its partitions unmounted:

```sh
sudo dd if=target/images/<build-config>/<preset>/hdd-grub.img of="$DEVICE" bs=4M conv=fsync status=progress
sync
```

This overwrites the USB disk's partition table and first 512 MiB. It requires
a USB drive with 512-byte logical sectors and at least 512 MiB capacity; the
current image geometry does not support 4Kn media. `lsblk -o
NAME,MODEL,SERIAL,SIZE,LOG-SEC,MOUNTPOINTS` on the host, or `lsblk` and
`lsblk -i` in osx64, show the information needed to identify the drive.
Choose the USB's Legacy BIOS boot entry on the 8570p. The image has its own
kernel and user programs, so this test does not depend on PXE or the AHCI
installation. The remaining space on a larger USB drive is unused.

For a target-side write, `make image-grub-kit-xz` makes a smaller transfer
artifact beside the image. Transfer that `.xz` file to the running osx64
machine, decompress it to a regular file, then write the image with the
default sbase `dd` to the **unmounted whole-disk** node:

```sh
# After publishing the .xz artifact as usb/hdd-grub.img.xz in the host's
# /var/lib/tftp/osx64 TFTP root:
tftp get 192.168.77.1 usb/hdd-grub.img.xz /persist/hdd-grub.img.xz
xzdec -cd /persist/hdd-grub.img.xz > /persist/hdd-grub.img
dd if=/persist/hdd-grub.img of=/dev/sdX bs=32k
sync
usb unplug /dev/sdX
```

The kernel and newlib expose byte counts and byte offsets for block-device
file descriptors; sbase `dd` uses that interface directly. This target-side
transfer and write sequence has not yet been verified end to end. Identify
the USB by `lsblk` and `lsblk -i` each time; the device letter is not fixed.

## Installing from individual artifacts on osx64

A target-native, from-scratch install needs more than `grub-mkimage`:
partition the destination with a 1 MiB embedding gap and active BOOT
partition, create two ext2 filesystems with distinct UUIDs, populate both
trees above, generate `core.img` for the new BOOT UUID, and write `boot.img`
and `core.img` to the correct sectors without damaging the partition table.
The current `mkcore BOOT_UUID [OUTPUT]` handles only core generation. The
current interactive `mbedit` requires an existing valid MBR, and
`mkfs.ext2` generates a UUID but does not accept an explicit one. There is
currently no single supported target-side command that performs this full
installation or validates its writes. The raw image is the supported path
for the first USB boot test.

For image creation inside osx64, install the toolkit under
`/opt/osx64-grub/2.16/`. `bin/grub-mkimage` accepts the usual GRUB options;
`bin/mkcore BOOT_UUID [OUTPUT]` is a small wrapper that embeds our BOOT UUID
search and module list. Both programs only create a `core.img` file. Writing
the MBR, the embedding area, the partition table, and the BOOT filesystem is a
separate install step. The `i386-pc` directory is needed while generating the
core; the current BOOT partition uses modules embedded in that core and does
not require all of these files under `/boot/grub`.

The host-built kit above is for installer images. For a target-native kit,
prepare sources on the development host with `make prepare-target-sources`,
transfer the source bundle, then run `make target-grub` on osx64. This builds
`grub-mkimage`, `boot.img`, and the i386-pc modules in
`target/build/native-grub/`, and stages the kit at
`sdk/root/opt/osx64-grub/2.16/`. The target does not need Python, Bison, or
Flex; the host prepares their generated GRUB inputs. See the
[target build](../../docs/install/03-build-on-target.md) and
[target install](../../docs/install/04-install-target-build.md) steps.
