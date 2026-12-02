#!/bin/sh
# Remove a USB disk while a manual scan is requested, then reinsert and scan.
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$repo"
make -s -j"${JOBS:-8}" all
build=$(make -s --eval 'show-key:;@echo $(BUILD_CONFIG)' show-key)
image="target/images/$build/default/hdd.img"
test_dir=$(mktemp -d "${TMPDIR:-/tmp}/osx64-usb-scan-remove.XXXXXX")
trap 'status=$?; if [ "$status" -eq 0 ]; then rm -rf "$test_dir"; else echo "test artifacts: $test_dir" >&2; fi' EXIT

mkdir -p "$test_dir/usb-root"
printf 'scan-reinsert-ok\n' > "$test_dir/usb-root/known"
truncate -s 32M "$test_dir/usb.img"
parted -s "$test_dir/usb.img" mklabel msdos mkpart primary ext2 1MiB 31MiB
truncate -s 30M "$test_dir/usb.ext2"
mke2fs -q -F -t ext2 -b 4096 -d "$test_dir/usb-root" "$test_dir/usb.ext2"
dd if="$test_dir/usb.ext2" of="$test_dir/usb.img" bs=1M seek=1 conv=notrunc status=none

python3 tests/qemu_serial_dialogue.py \
    --image "$image" --usb-drive "$test_dir/usb.img" \
    --usb-controller "${USB_CONTROLLER:-xhci}" \
    --usb-remove-on SCAN_RACE_START --usb-reinsert-on SCAN_RACE_REMOVED \
    --accel "${QEMU_ACCEL:-kvm}" --cpu "${QEMU_CPU:-host}" \
    --cpus 2 --timeout "${QEMU_TIMEOUT:-120}" --char-delay 0.04 \
    --out-dir "$test_dir/run" \
    --step '@prompt::echo SCAN_RACE_START; usb scan; sleep 2; echo SCAN_RACE_REMOVED' \
    --step '@line:SCAN_RACE_START::' \
    --step '@line:SCAN_RACE_REMOVED::' \
    --step '@prompt::sleep 2' \
    --step '@prompt::usb scan' \
    --step '@prompt::lsblk' \
    --step 'sdc::mount /dev/sdc1 /mnt' \
    --step '@prompt::cat /mnt/known' \
    --step '@line:scan-reinsert-ok::' \
    --step '@prompt::umount /mnt' \
    --reject '[ PANIC ]'

echo 'USB scan/removal QEMU test passed'
