#!/bin/sh
set -eu
repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$repo"
make -s -j"${JOBS:-8}" all
build=$(make -s --eval 'show-key:;@echo $(BUILD_CONFIG)' show-key)
layout="target/stage/$build/default/image-layout"
test_dir=$(mktemp -d "${TMPDIR:-/tmp}/osx64-shared-map.XXXXXX")
trap 'status=$?; if [ "$status" -eq 0 ]; then rm -rf "$test_dir"; else echo "test artifacts: $test_dir" >&2; fi' EXIT
mkdir -p "$test_dir/boot"
cp -a "$layout/boot/." "$test_dir/boot/"
gcc_include=$(gcc -print-file-name=include)
libgcc=$(gcc -print-libgcc-file-name)
user_obj="target/build/$build/usr/obj"
gcc -O2 -o "$test_dir/probe.o" -nostdinc \
    -isystem target/sysroot/newlib/include -isystem "$gcc_include" \
    -D__osx64__ -Iusr/newlib/include -Iusr/include -m64 -ffreestanding \
    -nostdlib -fno-builtin -fno-stack-protector -mcmodel=large \
    -mno-avx -mmmx -msse -mstackrealign -c tests/mmap_shared_probe.c
ld -m elf_x86_64 --entry=_user_start -o "$test_dir/boot/mmap_shared_probe" \
    "$user_obj/newlib/crt0.o" "$user_obj/newlib/syscalls.o" \
    "$test_dir/probe.o" "$user_obj/pub/sysapi.o" \
    target/sysroot/newlib/lib/libm.a target/sysroot/newlib/lib/libc.a \
    "$libgcc"
bash ./makeiso.sh "$test_dir/boot" "$layout/system" "$test_dir/disk.img"
python3 tests/qemu_serial_dialogue.py \
    --image "$test_dir/disk.img" \
    --accel "${QEMU_ACCEL:-kvm}" --cpu "${QEMU_CPU:-host}" \
    --cpus 2 --timeout "${QEMU_TIMEOUT:-90}" --verify-echo \
    --out-dir "$test_dir/run" \
    --step '@prompt::/boot/mmap_shared_probe' \
    --step 'SHARED_OK::' \
    --step '@prompt::reboot -f' \
    --step '@prompt::cat /root/shared-map-test' \
    --step 'Bxy::' \
    --reject 'SHARED_FAIL' --reject '[ PANIC ]'
echo 'Shared mapping QEMU test passed'
