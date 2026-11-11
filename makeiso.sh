#!/bin/bash
set -euo pipefail

cd -- "$(dirname -- "$0")"

img="target/hdd.img"
kernel="target/kernel.elf"
config="grub.cfg"
grub_dir="/usr/lib/grub/i386-pc"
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
if [[ ! "$root_uuid" =~ ^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$ ]]; then
    echo "No valid root UUID found in $config" >&2
    exit 1
fi

mkdir -p target
work_dir=$(mktemp -d "${TMPDIR:-/tmp}/osx64-image.XXXXXX")
tmp_img=$(mktemp "${img}.XXXXXX")

# The first partition contains the kernel, GRUB configuration, and programs.
mkdir -p "$work_dir/root/boot/grub" "$work_dir/root/os"
cp -- "$kernel" "$work_dir/root/boot/kernel.elf"
cp -- "$config" "$work_dir/root/boot/grub/grub.cfg"
if (( $# > 0 )); then
    cp -- "$@" "$work_dir/root/os/"
fi

truncate -s 19M "$work_dir/p1.img"
truncate -s 60M "$work_dir/p2.img"
mke2fs -q -F -t ext2 -U "$root_uuid" -d "$work_dir/root" "$work_dir/p1.img"
mke2fs -q -F -t ext2 "$work_dir/p2.img"

# GRUB's core image occupies the gap between the MBR and partition 1.
cat > "$work_dir/load.cfg" <<'EOF'
set root=(hd0,msdos1)
set prefix=($root)/boot/grub
normal
EOF
grub-mkimage -O i386-pc -d "$grub_dir" -p '(hd0,msdos1)/boot/grub' \
    -c "$work_dir/load.cfg" -o "$work_dir/core.img" \
    biosdisk part_msdos ext2 normal configfile multiboot all_video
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

truncate -s 100M "$tmp_img"
parted -s "$tmp_img" mklabel msdos
parted -s "$tmp_img" mkpart primary ext2 1MiB 20MiB
parted -s "$tmp_img" mkpart primary ext2 20MiB 80MiB
parted -s "$tmp_img" set 1 boot on

dd if="$work_dir/p1.img" of="$tmp_img" bs=1M seek=1 conv=notrunc status=none
dd if="$work_dir/p2.img" of="$tmp_img" bs=1M seek=20 conv=notrunc status=none
# Keep the partition table and MBR signature created by parted.
dd if="$grub_dir/boot.img" of="$tmp_img" bs=1 count=440 conv=notrunc status=none
dd if="$work_dir/core.img" of="$tmp_img" bs=512 seek=1 conv=notrunc status=none

mv -f -- "$tmp_img" "$img"
tmp_img=""
echo "Raw hard disk image created: $img"
