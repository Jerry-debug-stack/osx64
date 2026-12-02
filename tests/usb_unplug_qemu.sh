#!/bin/sh
# Drop a mounted USB disk with dirty cached data and an open file. The stale
# fd must fail and keep umount busy until closed; a new scan must reattach it.
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$repo"
make -s -j"${JOBS:-8}" all
build=$(make -s --eval 'show-key:;@echo $(BUILD_CONFIG)' show-key)
image="target/images/$build/default/hdd.img"
test_dir=$(mktemp -d "${TMPDIR:-/tmp}/osx64-usb-unplug.XXXXXX")
mkdir -p "$test_dir/usb-root"
printf 'known-before-removal\n' > "$test_dir/usb-root/known"
cat > "$test_dir/usb-root/drop.sh" <<'EOF'
exec 3</mnt/known
echo unflushed > /mnt/drop-data
echo USB_WRITTEN
sleep 2
cat /mnt/known || echo USB_READ_FAILED
cat <&3 || echo USB_FD_FAILED
umount /mnt || echo OFFLINE_FD_BUSY
exec 3<&-
echo USB_FD_CLOSED
EOF
truncate -s 32M "$test_dir/usb.img"
parted -s "$test_dir/usb.img" mklabel msdos mkpart primary ext2 1MiB 31MiB
truncate -s 30M "$test_dir/usb.ext2"
mke2fs -q -F -t ext2 -b 4096 -d "$test_dir/usb-root" "$test_dir/usb.ext2"
dd if="$test_dir/usb.ext2" of="$test_dir/usb.img" bs=1M seek=1 conv=notrunc status=none

python3 tests/qemu_serial_dialogue.py \
    --image "$image" --usb-drive "$test_dir/usb.img" \
    --usb-controller "${USB_CONTROLLER:-xhci}" \
    --usb-remove-on USB_WRITTEN --usb-reinsert-on OFFLINE_UMOUNT_OK \
    --accel "${QEMU_ACCEL:-kvm}" --cpu "${QEMU_CPU:-host}" \
    --cpus 2 --timeout "${QEMU_TIMEOUT:-120}" --char-delay 0.04 \
    --out-dir "$test_dir/run" \
    --step '@prompt::usb scan' \
    --step '@prompt::mount /dev/sdb1 /mnt' \
    --step '@prompt::sh /mnt/drop.sh' \
    --step '@line:USB_WRITTEN::' \
    --step '@line:USB_READ_FAILED::' \
    --step '@line:USB_FD_FAILED::' \
    --step '@line:OFFLINE_FD_BUSY::' \
    --step '@line:USB_FD_CLOSED::' \
    --step '@prompt::echo USB_CLOSED' \
    --step '@line:USB_CLOSED::' \
    --step '@prompt::umount /mnt && echo OFFLINE_UMOUNT_OK' \
    --step '@line:OFFLINE_UMOUNT_OK::' \
    --step '@prompt::sleep 2' \
    --step '@prompt::usb scan' \
    --step '@prompt::lsblk' \
    --step 'sdc::mount /dev/sdc1 /mnt' \
    --step '@prompt::cat /mnt/known' \
    --step '@line:known-before-removal::' \
    --step '@prompt::umount /mnt' \
    --reject '[ PANIC ]'

echo "USB surprise-removal QEMU test passed; log: $test_dir/run/serial.log"
