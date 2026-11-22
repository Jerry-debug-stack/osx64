#!/bin/sh
# Explicitly build and activate one PXE release.
# Usage: publish-pxe.sh [RELEASE_ID]
set -eu
SELF=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO=$(CDPATH= cd -- "$SELF/../.." && pwd)
TFTP=${PXE_DIR:-/var/lib/tftp/osx64}
STAGE=${PXE_STAGE_DIR:-"$REPO/../.pxe-stage"}
PATH=/usr/bin:/bin
export PATH

mkdir -p "$TFTP/releases" "$STAGE"
if [ ! -s "$STAGE/boot/grub/i386-pc/core.0" ]; then
    grub-mknetdir --net-directory="$STAGE" >/dev/null
fi
mkdir -p "$TFTP/boot/grub"
if [ ! -s "$TFTP/boot/grub/i386-pc/core.0" ]; then
    cp -a "$STAGE/boot/grub/." "$TFTP/boot/grub/"
fi
cd "$REPO"
make -j"$(nproc)" pxe-stage PXE_DIR="$STAGE"

if [ "${1:-}" ]; then
    RELEASE=$1
else
    RELEASE=$(git -C "$REPO" rev-parse --short=12 HEAD 2>/dev/null || echo local)-$(date +%Y%m%d-%H%M%S)
fi
case "$RELEASE" in
    *[!A-Za-z0-9._-]*|''|.|..|*..*) echo "Invalid release id: $RELEASE" >&2; exit 1;;
esac

DEST="$TFTP/releases/$RELEASE"
rm -rf "$DEST"
mkdir -p "$DEST/boot/grub"
cp -- "$STAGE/kernel.elf" "$STAGE/user-update.tar" "$DEST/"
cp -- "$STAGE/boot/grub/grub.cfg" "$DEST/boot/grub/grub.cfg"
printf '%s\n' "$RELEASE" > "$DEST/RELEASE"
printf '%s\n' "$RELEASE" > "$TFTP/releases/.current.tmp"
mv -- "$TFTP/releases/.current.tmp" "$TFTP/CURRENT"

# Activate atomically.  The GRUB core and modules are shared and are not
# rewritten by a normal release switch.
cp -- "$DEST/kernel.elf" "$TFTP/.kernel.tmp"
mv -- "$TFTP/.kernel.tmp" "$TFTP/kernel.elf"
cp -- "$DEST/user-update.tar" "$TFTP/.user-update.tmp"
mv -- "$TFTP/.user-update.tmp" "$TFTP/user-update.tar"
cp -- "$DEST/boot/grub/grub.cfg" "$TFTP/boot/grub/.grub.cfg.tmp"
mv -- "$TFTP/boot/grub/.grub.cfg.tmp" "$TFTP/boot/grub/grub.cfg"
echo "published and activated PXE release $RELEASE"
