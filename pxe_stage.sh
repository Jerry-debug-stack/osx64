#!/bin/bash
set -euo pipefail

if (( $# != 6 )); then
    echo "Usage: $0 KERNEL_ELF USER_BUNDLE GRUB_CFG TFTP_ROOT module|disk ROOT_UUID" >&2
    exit 2
fi
kernel=$1
bundle=$2
source_config=$3
tftp_root=$4
boot_mode=${5:-module}
if [[ "$boot_mode" != module && "$boot_mode" != disk ]]; then
    echo "Invalid PXE user mode: $boot_mode" >&2
    exit 2
fi
if [[ ! -f "$kernel" || ! -f "$source_config" ||
      ! -d "$tftp_root/boot/grub" ]]; then
    echo "Missing PXE input or TFTP GRUB directory" >&2
    exit 1
fi
if [[ "$boot_mode" == module && ! -f "$bundle" ]]; then
    echo "Missing PXE user bundle" >&2
    exit 1
fi
root_uuid=$6
net_option=$(sed -nE 's/.*(net\.ip=[0-9.]+).*/\1/p' "$source_config" | head -n 1)
net_mask_option=$(sed -nE 's/.*(net\.mask=[0-9.]+).*/\1/p' "$source_config" | head -n 1)
net_gateway_option=$(sed -nE 's/.*(net\.gateway=[0-9.]+).*/\1/p' "$source_config" | head -n 1)
if [[ ! "$root_uuid" =~ ^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$ ]]; then
    echo "No valid PXE root UUID: $root_uuid" >&2
    exit 1
fi

kernel_tmp=$(mktemp "$tftp_root/.kernel.XXXXXX")
bundle_tmp=
if [[ "$boot_mode" == module ]]; then
    bundle_tmp=$(mktemp "$tftp_root/.user-update.XXXXXX")
fi
config_tmp=$(mktemp "$tftp_root/boot/grub/.grub.cfg.XXXXXX")
mode_tmp=$(mktemp "$tftp_root/.user-mode.XXXXXX")
cleanup() { rm -f -- "$kernel_tmp" "$config_tmp" "$mode_tmp"; [[ -z "$bundle_tmp" ]] || rm -f -- "$bundle_tmp"; }
trap cleanup EXIT
cp -- "$kernel" "$kernel_tmp"
if [[ "$boot_mode" == module ]]; then
    cp -- "$bundle" "$bundle_tmp"
    chmod 644 "$bundle_tmp"
fi
chmod 644 "$kernel_tmp"
printf '%s\n' "$boot_mode" > "$mode_tmp"
chmod 644 "$mode_tmp"
if [[ "$boot_mode" == module ]]; then
cat > "$config_tmp" <<EOF
set timeout=1
set default=0

menuentry 'osx64 PXE kernel with RAM user bundle' {
    insmod multiboot
    insmod all_video
    multiboot (tftp)/kernel.elf root=UUID=$root_uuid user=module $net_option $net_mask_option $net_gateway_option
    module (tftp)/user-update.tar osx64-user-update
    boot
}

menuentry 'osx64 PXE kernel with installed disk userspace' {
    insmod multiboot
    insmod all_video
    multiboot (tftp)/kernel.elf root=UUID=$root_uuid $net_option $net_mask_option $net_gateway_option
    boot
}
EOF
else
cat > "$config_tmp" <<EOF
set timeout=1
set default=0

menuentry 'osx64 PXE kernel with installed disk userspace' {
    insmod multiboot
    insmod all_video
    multiboot (tftp)/kernel.elf root=UUID=$root_uuid $net_option $net_mask_option $net_gateway_option
    boot
}
EOF
fi
chmod 644 "$config_tmp"
if [[ "$boot_mode" == module ]]; then
    mv -f -- "$bundle_tmp" "$tftp_root/user-update.tar"
fi
mv -f -- "$kernel_tmp" "$tftp_root/kernel.elf"
mv -f -- "$config_tmp" "$tftp_root/boot/grub/grub.cfg"
mv -f -- "$mode_tmp" "$tftp_root/USER_MODE"
echo "Staged PXE kernel and $boot_mode userspace in $tftp_root"
