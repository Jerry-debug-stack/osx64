#!/bin/sh
# Build the removable-media EFI loader for a particular ext2 BOOT UUID.
set -eu

if [ "$#" -ne 2 ]; then
    echo "usage: $0 BOOT_UUID OUTPUT_EFI" >&2
    exit 2
fi
boot_uuid=$1
output=$2
if ! printf '%s\n' "$boot_uuid" | LC_ALL=C grep -Eq \
    '^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$'; then
    echo "invalid BOOT UUID: $boot_uuid" >&2
    exit 2
fi

grub_mkimage=${GRUB_MKIMAGE:-grub-mkimage}
command -v "$grub_mkimage" >/dev/null 2>&1 || {
    echo "grub-mkimage is required on the host" >&2
    exit 2
}
mkdir -p "$(dirname "$output")"
early=$(mktemp "${TMPDIR:-/tmp}/osx64-efi.XXXXXX")
temporary=$(mktemp "${output}.XXXXXX")
trap 'rm -f -- "$early" "$temporary"' EXIT HUP INT TERM
cat > "$early" <<EOF
insmod part_msdos
insmod ext2
search --no-floppy --fs-uuid --set=root $boot_uuid
set prefix=(\$root)/grub
configfile (\$root)/grub/grub.cfg
EOF
"$grub_mkimage" -O x86_64-efi -p /grub -c "$early" -o "$temporary" \
    part_gpt part_msdos fat ext2 search search_fs_uuid configfile \
    multiboot2 all_video serial normal
test -s "$temporary"
chmod 644 "$temporary"
mv -- "$temporary" "$output"
printf '%s\n' "$output"
