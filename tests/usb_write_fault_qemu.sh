#!/bin/sh
# Fail one USB file-data write, then verify explicit retry and remount.
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$repo"
make -s -j"${JOBS:-8}" all
build=$(make -s --eval 'show-key:;@echo $(BUILD_CONFIG)' show-key)
image="target/images/$build/default/hdd.img"
test_dir=$(mktemp -d "${TMPDIR:-/tmp}/osx64-usb-write-fault.XXXXXX")
trap 'status=$?; if [ "$status" -eq 0 ]; then rm -rf "$test_dir"; else echo "test artifacts: $test_dir" >&2; fi' EXIT

mkdir -p "$test_dir/usb-root"
printf 'A\n' > "$test_dir/usb-root/data"
truncate -s 4096 "$test_dir/usb-root/data"
gcc_include=$(gcc -print-file-name=include)
libgcc=$(gcc -print-libgcc-file-name)
user_obj="target/build/$build/usr/obj"
gcc -O2 -o "$test_dir/probe.o" -nostdinc \
    -isystem target/sysroot/newlib/include -isystem "$gcc_include" \
    -D__osx64__ -Iusr/newlib/include -Iusr/include -m64 -ffreestanding \
    -nostdlib -fno-builtin -fno-stack-protector -mcmodel=large \
    -mno-avx -mmmx -msse -mstackrealign -c tests/usb_write_fault_probe.c
ld -m elf_x86_64 --entry=_user_start -o "$test_dir/usb-root/probe" \
    "$user_obj/newlib/crt0.o" "$user_obj/newlib/syscalls.o" \
    "$test_dir/probe.o" "$user_obj/pub/sysapi.o" \
    target/sysroot/newlib/lib/libm.a target/sysroot/newlib/lib/libc.a \
    "$libgcc"

truncate -s 32M "$test_dir/usb.img"
parted -s "$test_dir/usb.img" mklabel msdos mkpart primary ext2 1MiB 31MiB
truncate -s 30M "$test_dir/usb.ext2"
mke2fs -q -F -t ext2 -b 4096 -d "$test_dir/usb-root" "$test_dir/usb.ext2"
dd if="$test_dir/usb.ext2" of="$test_dir/usb.img" bs=1M seek=1 conv=notrunc status=none

file_block=$(debugfs -R 'bmap /data 0' "$test_dir/usb.ext2" 2>/dev/null | tr -d '[:space:]')
case $file_block in
    ''|*[!0-9]*) echo 'Could not locate USB file-data block' >&2; exit 1 ;;
esac
test "$file_block" -gt 0
sector=$((2048 + file_block * 8))
cat > "$test_dir/blkdebug.conf" <<EOF
[inject-error]
event = "write_aio"
iotype = "write"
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
    --step '@prompt::/mnt/probe' \
    --step '@line:USB_WRITE_FAILED::' \
    --step '@line:USB_WRITE_RETRY_OK::' \
    --step '@prompt::umount /mnt' \
    --step '@prompt::mount /dev/sdb1 /mnt' \
    --step '@prompt::dd if=/mnt/data bs=1 count=1' \
    --step 'Z::' \
    --step '@prompt::umount /mnt' \
    --reject 'USB_WRITE_RETRY_FAIL' --reject '[ PANIC ]'

echo 'USB write-fault recovery QEMU test passed'
