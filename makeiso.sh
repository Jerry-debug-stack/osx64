#!/bin/bash
set -euo pipefail

cd -- "$(dirname -- "$0")"

if (( $# != 3 )); then
    echo "Usage: $0 STAGED_BOOT STAGED_SYSTEM OUTPUT_IMAGE" >&2
    exit 2
fi
stage_boot=$1
stage_system=$2
img=$3
image_mib=${IMAGE_SIZE_MIB:-512}
if [[ ! "$image_mib" =~ ^[0-9]+$ ]] || (( image_mib < 512 )); then
    echo "IMAGE_SIZE_MIB must be an integer of at least 512" >&2
    exit 2
fi
system_mib=$((image_mib - 34))
config="$stage_boot/grub/grub.cfg"
if [[ ! -f "$stage_boot/kernels/fallback/kernel.elf" || ! -f "$stage_boot/osx64-boot.marker" ||
      ! -f "$config" || ! -d "$stage_system" ]]; then
    echo "Incomplete staged partitions" >&2
    exit 1
fi
if [[ -n "${GRUB_HOST_PREFIX:-}" ]]; then
    grub_dir="$GRUB_HOST_PREFIX/lib/grub/i386-pc"
    grub_mkimage="$GRUB_HOST_PREFIX/bin/grub-mkimage"
else
    grub_dir="/usr/lib/grub/i386-pc"
    grub_mkimage=$(command -v grub-mkimage || true)
fi
if [[ ! -f "$grub_dir/boot.img" || ! -x "$grub_mkimage" ]]; then
    echo "Incomplete host GRUB kit: $grub_dir" >&2
    exit 1
fi
work_dir=""
tmp_img=""

cleanup() {
    if [[ -n "$work_dir" ]]; then
        rm -rf -- "$work_dir"
    fi
    if [[ -n "$tmp_img" ]]; then
        rm -f -- "$tmp_img"
    fi
}
trap cleanup EXIT

root_uuid=$(sed -nE 's/.*root=UUID=([0-9a-fA-F-]{36}).*/\1/p' "$config" | head -n 1)
uuid_pattern='^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$'
if [[ ! "$root_uuid" =~ $uuid_pattern ]]; then
    echo "Missing or invalid SYSTEM UUID in $config" >&2
    exit 1
fi
if [[ "${UNIQUE_SYSTEM_UUID:-0}" == 1 ]]; then
    # A removable test image must not share a root UUID with an installed disk.
    # Change only this image's staged GRUB menu, not the repository or PXE menu.
    image_root_uuid=$(uuidgen | tr '[:upper:]' '[:lower:]')
fi
boot_uuid=$(uuidgen | tr '[:upper:]' '[:lower:]')

mkdir -p "$(dirname -- "$img")"
work_dir=$(mktemp -d "${TMPDIR:-/tmp}/osx64-image.XXXXXX")
tmp_img=$(mktemp "${img}.XXXXXX")

if [[ "${UNIQUE_SYSTEM_UUID:-0}" == 1 ]]; then
    mkdir -p "$work_dir/boot"
    cp -a -- "$stage_boot/." "$work_dir/boot/"
    sed -i "s/root=UUID=$root_uuid/root=UUID=$image_root_uuid/g" \
        "$work_dir/boot/grub/grub.cfg"
    stage_boot="$work_dir/boot"
    root_uuid=$image_root_uuid
fi

truncate -s 32M "$work_dir/boot.img"
truncate -s "${system_mib}M" "$work_dir/system.img"
mke2fs -q -F -t ext2 -U "$boot_uuid" -d "$stage_boot" "$work_dir/boot.img"
mke2fs -q -F -t ext2 -I 256 -O extra_isize -U "$root_uuid" \
    -d "$stage_system" "$work_dir/system.img"

# GRUB's core image occupies the gap between the MBR and BOOT partition.
# The BOOT UUID is unique to this image; the marker is only a human-readable
# layout identifier and is not used to select among multiple bootable disks.
cat > "$work_dir/load.cfg" <<EOF
search --fs-uuid --set=root $boot_uuid
set prefix=(\$root)/grub
normal
EOF
"$grub_mkimage" -O i386-pc -d "$grub_dir" -p /grub \
    -c "$work_dir/load.cfg" -o "$work_dir/core.img" \
    biosdisk part_msdos ext2 search search_fs_uuid normal configfile test multiboot all_video
core_size=$(stat -c %s "$work_dir/core.img")
if (( core_size > 2047 * 512 )); then
    echo "GRUB core image does not fit before the first partition" >&2
    exit 1
fi
boot_start=$(od -An -tu4 -j92 -N4 "$grub_dir/boot.img")
core_start=$(od -An -tu8 -j500 -N8 "$work_dir/core.img")
core_sectors=$(od -An -tu2 -j508 -N2 "$work_dir/core.img")
if (( boot_start != 1 || core_start != 2 || core_sectors != (core_size - 512 + 511) / 512 )); then
    echo "Unexpected GRUB disk sector map" >&2
    exit 1
fi

truncate -s "${image_mib}M" "$tmp_img"
parted -s "$tmp_img" mklabel msdos
parted -s "$tmp_img" mkpart primary ext2 1MiB 33MiB
parted -s "$tmp_img" mkpart primary ext2 33MiB "$((image_mib - 1))MiB"
parted -s "$tmp_img" set 1 boot on

dd if="$work_dir/boot.img" of="$tmp_img" bs=1M seek=1 conv=notrunc,sparse status=none
dd if="$work_dir/system.img" of="$tmp_img" bs=1M seek=33 conv=notrunc,sparse status=none
# Keep the partition table and MBR signature created by parted.
dd if="$grub_dir/boot.img" of="$tmp_img" bs=1 count=440 conv=notrunc status=none
dd if="$work_dir/core.img" of="$tmp_img" bs=512 seek=1 conv=notrunc status=none

mv -f -- "$tmp_img" "$img"
tmp_img=""
echo "Raw hard disk image created: $img"
echo "BOOT UUID: $boot_uuid"
echo "SYSTEM UUID: $root_uuid"
