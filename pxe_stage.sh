#!/bin/bash
set -euo pipefail

if (( $# != 4 )); then
    echo "Usage: $0 KERNEL_ELF USER_BUNDLE GRUB_CFG TFTP_ROOT" >&2
    exit 2
fi
kernel=$1
bundle=$2
source_config=$3
tftp_root=$4
if [[ ! -f "$kernel" || ! -f "$bundle" || ! -f "$source_config" ||
      ! -d "$tftp_root/boot/grub" ]]; then
    echo "Missing PXE input or TFTP GRUB directory" >&2
    exit 1
fi
root_uuid=$(sed -nE 's/.*root=UUID=([0-9a-fA-F-]{36}).*/\1/p' "$source_config" | head -n 1)
if [[ ! "$root_uuid" =~ ^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$ ]]; then
    echo "No valid root UUID in $source_config" >&2
    exit 1
fi

kernel_tmp=$(mktemp "$tftp_root/.kernel.XXXXXX")
bundle_tmp=$(mktemp "$tftp_root/.user-update.XXXXXX")
config_tmp=$(mktemp "$tftp_root/boot/grub/.grub.cfg.XXXXXX")
cleanup() { rm -f -- "$kernel_tmp" "$bundle_tmp" "$config_tmp"; }
trap cleanup EXIT
cp -- "$kernel" "$kernel_tmp"
cp -- "$bundle" "$bundle_tmp"
chmod 644 "$kernel_tmp" "$bundle_tmp"
cat > "$config_tmp" <<EOF
set timeout=1
set default=0

menuentry 'osx64 PXE kernel and user bundle' {
    insmod multiboot
    insmod all_video
    multiboot (tftp)/kernel.elf root=UUID=$root_uuid
    module (tftp)/user-update.tar osx64-user-update
    boot
}
EOF
chmod 644 "$config_tmp"
mv -f -- "$bundle_tmp" "$tftp_root/user-update.tar"
mv -f -- "$kernel_tmp" "$tftp_root/kernel.elf"
mv -f -- "$config_tmp" "$tftp_root/boot/grub/grub.cfg"
echo "Staged PXE kernel and user bundle in $tftp_root"
