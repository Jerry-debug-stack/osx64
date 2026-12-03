#!/bin/sh
# A removable USB ext2 disk shares the block cache, survives sync/reboot,
# and can be safely unplugged after umount. Uses disposable QEMU overlays.
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$repo"
make -s -j"${JOBS:-8}" all
build=$(make -s --eval 'show-key:;@echo $(BUILD_CONFIG)' show-key)
image="target/images/$build/default/hdd.img"
test_dir=$(mktemp -d "${TMPDIR:-/tmp}/osx64-usb-cache.XXXXXX")
mkdir -p "$test_dir/usb-root"
cat > "$test_dir/usb-root/cache-check.sh" <<'EOF'
before=$(cat /sys/block_cache/dirty_bytes)
echo usb-cache-persist > /mnt/cache-test
after=$(cat /sys/block_cache/dirty_bytes)
if [ "$after" -gt "$before" ]; then
    echo USB_CACHE_USED
else
    echo USB_CACHE_MISS
fi
sync
if [ "$(cat /sys/block_cache/dirty_bytes)" -eq 0 ]; then
    echo USB_CACHE_CLEAN
else
    echo USB_CACHE_STILL_DIRTY
fi
EOF
truncate -s 32M "$test_dir/usb.img"
parted -s "$test_dir/usb.img" mklabel msdos mkpart primary ext2 1MiB 31MiB
truncate -s 30M "$test_dir/usb.ext2"
mke2fs -q -F -t ext2 -b 4096 -d "$test_dir/usb-root" "$test_dir/usb.ext2"
dd if="$test_dir/usb.ext2" of="$test_dir/usb.img" bs=1M seek=1 conv=notrunc status=none

python3 tests/qemu_serial_dialogue.py \
    --image "$image" --usb-drive "$test_dir/usb.img" \
    --usb-controller "${USB_CONTROLLER:-xhci}" \
    --accel "${QEMU_ACCEL:-kvm}" --cpu "${QEMU_CPU:-host}" \
    --cpus 2 --timeout "${QEMU_TIMEOUT:-120}" --verify-echo \
    --out-dir "$test_dir/run" \
    --step '@prompt::usb scan' \
    --step '@prompt::lsblk' \
    --step 'sdb1::mount /dev/sdb1 /mnt' \
    --step '@prompt::sh /mnt/cache-check.sh' \
    --step 'USB_CACHE_USED::' \
    --step 'USB_CACHE_CLEAN::' \
    --step '@prompt::umount /mnt' \
    --step '@prompt::reboot -f' \
    --step '[  VFS  ] SYSTEM mounted as /::' \
    --step '@prompt::mount /dev/sdb1 /mnt' \
    --step '@prompt::cat /mnt/cache-test' \
    --step 'usb-cache-persist::umount /mnt' \
    --step '@prompt::usb unplug /dev/sdb' \
    --step 'USB disk safe to remove::' \
    --reject '[ PANIC ]' --reject 'detach failed' --reject 'I/O error' \
    --reject 'USB_CACHE_MISS' --reject 'USB_CACHE_STILL_DIRTY'

echo "USB block cache QEMU test passed; log: $test_dir/run/serial.log"
