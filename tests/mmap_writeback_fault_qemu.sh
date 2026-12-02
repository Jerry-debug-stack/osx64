#!/bin/sh
# Fail one mapped-file data write, retry fsync, then verify after reboot.
set -eu
repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$repo"
make -s -j"${JOBS:-8}" all
build=$(make -s --eval 'show-key:;@echo $(BUILD_CONFIG)' show-key)
layout="target/stage/$build/default/image-layout"
test_dir=$(mktemp -d "${TMPDIR:-/tmp}/osx64-mmap-fault.XXXXXX")
trap 'status=$?; if [ "$status" -eq 0 ]; then rm -rf "$test_dir"; else echo "test artifacts: $test_dir" >&2; fi' EXIT
mkdir -p "$test_dir/boot" "$test_dir/system"
cp -a "$layout/boot/." "$test_dir/boot/"
cp -a "$layout/system/." "$test_dir/system/"
sed -i '/^[[:space:]]*multiboot /s/$/ block.cache=off/' "$test_dir/boot/grub/grub.cfg"
mkdir -p "$test_dir/system/home/root"
printf A > "$test_dir/system/home/root/a"
truncate -s 4096 "$test_dir/system/home/root/a"

gcc_include=$(gcc -print-file-name=include)
libgcc=$(gcc -print-libgcc-file-name)
user_obj="target/build/$build/usr/obj"
gcc -O2 -o "$test_dir/probe.o" -nostdinc \
    -isystem target/sysroot/newlib/include -isystem "$gcc_include" \
    -D__osx64__ -Iusr/newlib/include -Iusr/include -m64 -ffreestanding \
    -nostdlib -fno-builtin -fno-stack-protector -mcmodel=large \
    -mno-avx -mmmx -msse -mstackrealign -c tests/mmap_writeback_fault_probe.c
ld -m elf_x86_64 --entry=_user_start -o "$test_dir/boot/f" \
    "$user_obj/newlib/crt0.o" "$user_obj/newlib/syscalls.o" \
    "$test_dir/probe.o" "$user_obj/pub/sysapi.o" \
    target/sysroot/newlib/lib/libm.a target/sysroot/newlib/lib/libc.a \
    "$libgcc"
bash ./makeiso.sh "$test_dir/boot" "$test_dir/system" "$test_dir/disk.img"

system_lba=$(od -An -tu4 -j470 -N4 "$test_dir/disk.img" | tr -d ' ')
dd if="$test_dir/disk.img" of="$test_dir/system.ext2" bs=512 \
    skip="$system_lba" conv=sparse status=none
block_size=$(dumpe2fs -h "$test_dir/system.ext2" 2>/dev/null |
    sed -n 's/^Block size:[[:space:]]*//p')
file_block=$(debugfs -R 'bmap /home/root/a 0' \
    "$test_dir/system.ext2" 2>/dev/null | tr -d '[:space:]')
case $block_size:$file_block in
    *[!0-9:]*|:*|*:) echo 'Could not locate mapped-file data block' >&2; exit 1;;
esac
test "$file_block" -gt 0
sector=$((system_lba + file_block * block_size / 512))
cat > "$test_dir/blkdebug.conf" <<EOF
# AHCI retries a failed command once. Fail both attempts, then allow fsync's
# explicit retry to reach the disk.
[inject-error]
event = "write_aio"
iotype = "write"
errno = "5"
sector = "$sector"
once = "on"

[inject-error]
event = "write_aio"
iotype = "write"
errno = "5"
sector = "$sector"
once = "on"
EOF

python3 tests/qemu_serial_dialogue.py \
    --image "$test_dir/disk.img" --blkdebug-config "$test_dir/blkdebug.conf" \
    --accel "${QEMU_ACCEL:-kvm}" --cpu "${QEMU_CPU:-host}" \
    --cpus 2 --timeout "${QEMU_TIMEOUT:-120}" --verify-echo \
    --out-dir "$test_dir/run" \
    --step '@prompt::/boot/f' \
    --step 'MMAP_RETRY_OK::' \
    --step '@prompt::reboot -f' \
    --step '@prompt::cat /root/a' \
    --step 'Z::' \
    --reject 'MMAP_RETRY_FAIL' --reject '[ PANIC ]'
echo 'Mapped-file writeback retry QEMU test passed'
