#!/bin/sh
# Exercise EHCI BOT reads across two mount cycles.  This caught a timer
# re-arm race that used to defer the EHCI worker for many seconds.
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$repo"
make -s -j"${JOBS:-8}" all
build=$(make -s --eval 'show-key:;@echo $(BUILD_CONFIG)' show-key)
image="target/images/$build/default/hdd.img"
test_dir=$(mktemp -d "${TMPDIR:-/tmp}/osx64-ehci-read.XXXXXX")
mkdir -p "$test_dir/usb-root"
printf 'EHCI_READ_OK\n' > "$test_dir/usb-root/known"
truncate -s 32M "$test_dir/usb.img"
parted -s "$test_dir/usb.img" mklabel msdos mkpart primary ext2 1MiB 31MiB
truncate -s 30M "$test_dir/usb.ext2"
mke2fs -q -F -t ext2 -b 4096 -d "$test_dir/usb-root" "$test_dir/usb.ext2"
dd if="$test_dir/usb.ext2" of="$test_dir/usb.img" bs=1M seek=1 conv=notrunc status=none

python3 tests/qemu_serial_dialogue.py \
    --image "$image" --usb-drive "$test_dir/usb.img" \
    --usb-controller ehci \
    --accel "${QEMU_ACCEL:-kvm}" --cpu "${QEMU_CPU:-host}" \
    --cpus 2 --timeout "${QEMU_TIMEOUT:-45}" \
    --out-dir "$test_dir/run" \
    --step '@prompt::usb scan' \
    --step '@prompt::mount /dev/sdb1 /mnt' \
    --step '@prompt::cat /mnt/known' \
    --step '@line:EHCI_READ_OK::' \
    --step '@prompt::umount /mnt' \
    --step '@prompt::mount /dev/sdb1 /mnt' \
    --step '@prompt::cat /mnt/known' \
    --step '@line:EHCI_READ_OK::' \
    --step '@prompt::umount /mnt' \
    --reject '[ PANIC ]' \
    --reject 'controller failed'

echo "EHCI mounted-read QEMU test passed; log: $test_dir/run/serial.log"
