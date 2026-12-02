#!/bin/sh
# A USB disk with no mount or open file can disappear without leaving its
# devfs node behind or blocking later manual scans.
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$repo"
make -s -j"${JOBS:-8}" all
build=$(make -s --eval 'show-key:;@echo $(BUILD_CONFIG)' show-key)
image="target/images/$build/default/hdd.img"
test_dir=$(mktemp -d "${TMPDIR:-/tmp}/osx64-usb-empty.XXXXXX")
trap 'status=$?; if [ "$status" -eq 0 ]; then rm -rf "$test_dir"; else echo "test artifacts: $test_dir" >&2; fi' EXIT
truncate -s 8M "$test_dir/usb.img"
case ${USB_CONTROLLER:-xhci} in
    xhci) offline_marker='disk offline' ;;
    ehci|uhci) offline_marker='disconnected' ;;
    *) echo 'Unsupported USB_CONTROLLER' >&2; exit 1 ;;
esac

python3 tests/qemu_serial_dialogue.py \
    --image "$image" --usb-drive "$test_dir/usb.img" \
    --usb-controller "${USB_CONTROLLER:-xhci}" \
    --usb-remove-on UNMOUNTED_READY \
    --accel "${QEMU_ACCEL:-kvm}" --cpu "${QEMU_CPU:-host}" \
    --cpus 2 --timeout "${QEMU_TIMEOUT:-120}" --char-delay 0.04 \
    --out-dir "$test_dir/run" \
    --step '@prompt::usb scan' \
    --step '@prompt::lsblk' \
    --step 'sdb::echo UNMOUNTED_READY' \
    --step '@line:UNMOUNTED_READY::' \
    --step "$offline_marker::ls /dev/sdb || echo DEVICE_GONE" \
    --step '@line:DEVICE_GONE::' \
    --step '@prompt::usb scan' \
    --step '@prompt::echo SCAN_AFTER_REMOVE_OK' \
    --step '@line:SCAN_AFTER_REMOVE_OK::' \
    --reject '[ PANIC ]'

echo 'Unmounted USB surprise-removal QEMU test passed'
