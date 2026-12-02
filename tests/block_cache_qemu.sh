#!/bin/sh
# Default AHCI writeback: a new file is readable immediately, is dirty before
# sync, becomes clean after sync, and survives a guest reboot. Uses an overlay.
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$repo"
make -j"${JOBS:-8}" all
build=$(make -s --eval 'show-key:;@echo $(BUILD_CONFIG)' show-key)
layout="target/stage/$build/default/image-layout"
test_dir=$(mktemp -d "${TMPDIR:-/tmp}/osx64-block-cache.XXXXXX")
mkdir -p "$test_dir/boot"
cp -a "$layout/boot/." "$test_dir/boot/"
dd if=/dev/urandom of="$test_dir/boot/range-1k.bin" bs=1M count=1 status=none
boot_cksum=$(cksum "$test_dir/boot/range-1k.bin" | cut -d ' ' -f1)
cat > "$test_dir/boot/cache-check.sh" <<'EOF'
printf 'mode='; cat /sys/block_cache/mode
echo cache-test-persist > /root/cache-test
cat /root/cache-test
cp /boot/kernels/fallback/kernel.elf /root/cache-big
printf 'before='; cat /sys/block_cache/dirty_bytes
sync
printf 'after='; cat /sys/block_cache/dirty_bytes
printf 'blocks='; cat /sys/block_cache/writeback_blocks
printf 'commands='; cat /sys/block_cache/writeback_commands
EOF
cat > "$test_dir/boot/range-check.sh" <<'EOF'
dd if=/boot/range-1k.bin bs=32768 2>/dev/null | cksum
cksum /boot/range-1k.bin
EOF
cat > "$test_dir/boot/umount-check.sh" <<'EOF'
mount /dev/sdb1 /mnt || exit 1
dd if=/mnt/range-4k.bin bs=32768 2>/dev/null | cksum
cksum /mnt/range-4k.bin || exit 10
printf 'read_blocks='; cat /sys/block_cache/read_fill_blocks
printf 'read_commands='; cat /sys/block_cache/read_fill_commands
echo forbidden >/dev/sdb1 || echo RAW_GUARD_OK
echo extra-disk-persist > /mnt/cache-file
umount /mnt || exit 2
mount /dev/sdb1 /mnt || exit 3
cat /mnt/cache-file || exit 4
umount /mnt || exit 5
echo raw-allowed >/dev/sdb1 || exit 7
mount /dev/sdb1 /mnt || exit 8
umount /mnt || exit 9
echo RAW_UNMOUNTED_OK
echo UMOUNT_OK
EOF
gcc_include=$(gcc -print-file-name=include)
libgcc=$(gcc -print-libgcc-file-name)
user_obj="target/build/$build/usr/obj"
gcc -O2 -o "$test_dir/o_sync_smoke.o" -nostdinc \
    -isystem target/sysroot/newlib/include -isystem "$gcc_include" \
    -D__osx64__ -Iusr/newlib/include -Iusr/include -m64 -ffreestanding \
    -nostdlib -fno-builtin -fno-stack-protector -mcmodel=large \
    -mno-avx -mmmx -msse -mstackrealign -c tests/o_sync_smoke.c
ld -m elf_x86_64 --entry=_user_start -o "$test_dir/boot/o_sync_smoke" \
    "$user_obj/newlib/crt0.o" "$user_obj/newlib/syscalls.o" \
    "$test_dir/o_sync_smoke.o" "$user_obj/pub/sysapi.o" \
    target/sysroot/newlib/lib/libm.a target/sysroot/newlib/lib/libc.a \
    "$libgcc"
gcc -O2 -o "$test_dir/mmap_cache_probe.o" -nostdinc \
    -isystem target/sysroot/newlib/include -isystem "$gcc_include" \
    -D__osx64__ -Iusr/newlib/include -Iusr/include -m64 -ffreestanding \
    -nostdlib -fno-builtin -fno-stack-protector -mcmodel=large \
    -mno-avx -mmmx -msse -mstackrealign -c tests/mmap_cache_probe.c
ld -m elf_x86_64 --entry=_user_start -o "$test_dir/boot/mmap_cache_probe" \
    "$user_obj/newlib/crt0.o" "$user_obj/newlib/syscalls.o" \
    "$test_dir/mmap_cache_probe.o" "$user_obj/pub/sysapi.o" \
    target/sysroot/newlib/lib/libm.a target/sysroot/newlib/lib/libc.a \
    "$libgcc"
bash ./makeiso.sh "$test_dir/boot" "$layout/system" "$test_dir/disk.img"

mkdir -p "$test_dir/scratch-root"
dd if=/dev/urandom of="$test_dir/scratch-root/range-4k.bin" bs=1M count=5 status=none
scratch_cksum=$(cksum "$test_dir/scratch-root/range-4k.bin" | cut -d ' ' -f1)
truncate -s 30M "$test_dir/scratch.ext2"
mke2fs -q -F -t ext2 -b 4096 -d "$test_dir/scratch-root" "$test_dir/scratch.ext2"
truncate -s 32M "$test_dir/scratch.img"
parted -s "$test_dir/scratch.img" mklabel msdos \
    mkpart primary ext2 1MiB 31MiB
dd if="$test_dir/scratch.ext2" of="$test_dir/scratch.img" \
    bs=1M seek=1 conv=notrunc status=none

python3 tests/qemu_serial_dialogue.py \
    --image "$test_dir/disk.img" \
    --extra-drive "$test_dir/scratch.img" \
    --accel "${QEMU_ACCEL:-kvm}" --cpu "${QEMU_CPU:-host}" \
    --cpus 2 --timeout "${QEMU_TIMEOUT:-90}" --verify-echo --out-dir "$test_dir/run" \
    --step '@prompt::/boot/o_sync_smoke' \
    --step 'O_SYNC_OK::' \
    --step '@prompt::/boot/mmap_cache_probe' \
    --step 'MMAP_CACHE_OK::' \
    --step '@prompt::sh /boot/cache-check.sh' \
    --step 'mode=2::' \
    --step 'cache-test-persist::' \
    --step 'before=::' \
    --step 'after=0::' \
    --step 'blocks=::' \
    --step 'commands=::' \
    --step '@prompt::sh /boot/range-check.sh' \
    --step "$boot_cksum 1048576::" \
    --step "$boot_cksum 1048576 /boot/range-1k.bin::" \
    --step '@prompt::sh /boot/umount-check.sh' \
    --step "$scratch_cksum 5242880::" \
    --step "$scratch_cksum 5242880 /mnt/range-4k.bin::" \
    --step 'read_blocks=::' \
    --step 'read_commands=::' \
    --step 'RAW_GUARD_OK::' \
    --step 'extra-disk-persist::' \
    --step 'RAW_UNMOUNTED_OK::' \
    --step 'UMOUNT_OK::' \
    --step '@prompt::reboot -f' \
    --step '@prompt::cat /root/cache-test' \
    --step 'cache-test-persist::' \
    --reject 'O_SYNC_FAIL' --reject 'before=0' \
    --reject 'syntax error' --reject '[ PANIC ]'
rg -q 'before=[1-9][0-9]*' "$test_dir/run/serial.log"
blocks=$(rg -o 'blocks=[0-9]+' "$test_dir/run/serial.log" | tail -1 | cut -d= -f2)
commands=$(rg -o 'commands=[0-9]+' "$test_dir/run/serial.log" | tail -1 | cut -d= -f2)
test "$blocks" -gt "$commands"
read_blocks=$(rg -o 'read_blocks=[0-9]+' "$test_dir/run/serial.log" | tail -1 | cut -d= -f2)
read_commands=$(rg -o 'read_commands=[0-9]+' "$test_dir/run/serial.log" | tail -1 | cut -d= -f2)
test "$read_blocks" -gt "$read_commands"
echo "Block cache QEMU test passed; log: $test_dir/run/serial.log"
