#!/bin/sh
# Fail a USB file-data read, then retry it without unplugging the disk.
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$repo"
make -s -j"${JOBS:-8}" all
build=$(make -s --eval 'show-key:;@echo $(BUILD_CONFIG)' show-key)
image="target/images/$build/default/hdd.img"
test_dir=$(mktemp -d "${TMPDIR:-/tmp}/osx64-usb-read-fault.XXXXXX")
trap 'status=$?; if [ "$status" -eq 0 ]; then rm -rf "$test_dir"; else echo "test artifacts: $test_dir" >&2; fi' EXIT

mkdir -p "$test_dir/usb-root"
printf 'usb-read-retry-ok\n' > "$test_dir/usb-root/known"
truncate -s 32M "$test_dir/usb.img"
parted -s "$test_dir/usb.img" mklabel msdos mkpart primary ext2 1MiB 31MiB
truncate -s 30M "$test_dir/usb.ext2"
mke2fs -q -F -t ext2 -b 4096 -d "$test_dir/usb-root" "$test_dir/usb.ext2"
dd if="$test_dir/usb.ext2" of="$test_dir/usb.img" bs=1M seek=1 conv=notrunc status=none

file_block=$(debugfs -R 'bmap /known 0' "$test_dir/usb.ext2" 2>/dev/null | tr -d '[:space:]')
case $file_block in
    ''|*[!0-9]*) echo 'Could not locate USB file-data block' >&2; exit 1 ;;
esac
test "$file_block" -gt 0
sector=$((2048 + file_block * 8))
cat > "$test_dir/blkdebug.conf" <<EOF
[inject-error]
event = "read_aio"
iotype = "read"
errno = "5"
sector = "$sector"
once = "on"
EOF

python3 tests/qemu_serial_dialogue.py \
    --image "$image" --usb-drive "$test_dir/usb.img" \
    --usb-blkdebug-config "$test_dir/blkdebug.conf" \
    --accel "${QEMU_ACCEL:-kvm}" --cpu "${QEMU_CPU:-host}" \
    --cpus 2 --timeout "${QEMU_TIMEOUT:-120}" --char-delay 0.04 \
    --out-dir "$test_dir/run" \
    --step '@prompt::usb scan' \
    --step '@prompt::mount /dev/sdb1 /mnt' \
    --step '@prompt::cat /mnt/known || echo READ_FAILED' \
    --step '@line:READ_FAILED::' \
    --step '@prompt::cat /mnt/known' \
    --step '@line:usb-read-retry-ok::' \
    --step '@prompt::umount /mnt' \
    --reject '[ PANIC ]'

echo 'USB read-fault recovery QEMU test passed'
