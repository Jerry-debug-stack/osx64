#!/bin/sh
# Activate an already-published PXE release without rebuilding it.
set -eu
REPO=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
TFTP=${PXE_DIR:-/var/lib/tftp/osx64}
[ "$#" = 1 ] || { echo "usage: use-pxe.sh RELEASE" >&2; exit 2; }
RELEASE=$1
case "$RELEASE" in
    *[!A-Za-z0-9._-]*|''|.|..|*..*) echo "Invalid release id: $RELEASE" >&2; exit 2;;
esac
DEST="$TFTP/releases/$RELEASE"
[ -f "$DEST/kernel.elf" ] && [ -f "$DEST/boot/grub/grub.cfg" ] || {
    echo "No published release: $RELEASE" >&2; exit 1;
}
MODE=module
if [ -f "$DEST/USER_MODE" ]; then MODE=$(cat "$DEST/USER_MODE"); fi
case "$MODE" in
    module) [ -s "$DEST/user-update.tar" ] || { echo "Missing user bundle: $RELEASE" >&2; exit 1; } ;;
    disk) ;;
    *) echo "Invalid PXE mode: $MODE" >&2; exit 1 ;;
esac
cp -- "$DEST/kernel.elf" "$TFTP/.kernel.tmp"
mv -- "$TFTP/.kernel.tmp" "$TFTP/kernel.elf"
if [ "$MODE" = module ]; then
    cp -- "$DEST/user-update.tar" "$TFTP/.user-update.tmp"
    mv -- "$TFTP/.user-update.tmp" "$TFTP/user-update.tar"
fi
cp -- "$DEST/boot/grub/grub.cfg" "$TFTP/boot/grub/.grub.cfg.tmp"
mv -- "$TFTP/boot/grub/.grub.cfg.tmp" "$TFTP/boot/grub/grub.cfg"
printf '%s\n' "$RELEASE" > "$TFTP/.current.tmp"
mv -- "$TFTP/.current.tmp" "$TFTP/CURRENT"
echo "activated PXE release $RELEASE"
