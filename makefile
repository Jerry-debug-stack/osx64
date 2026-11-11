.DEFAULT_GOAL := all

# tools are here.
nasm 			= nasm
ld   			= ld
gcc  			= gcc -O0 -o
objcopy			= objcopy

kinc			= include
uinc			= usr/include

k_cflags 		= -m64 -ffreestanding -nostdlib -fno-builtin -fno-stack-protector -mcmodel=large -mno-red-zone -Wall -Wextra -I$(kinc) -c -g \
	-mgeneral-regs-only -mno-mmx -mno-sse -mno-sse2  -mno-avx -mno-80387 -MMD -MP
u_cflags		= -m64 -ffreestanding -nostdlib -fno-builtin -fno-stack-protector -mcmodel=large -Wall -Wextra -mno-avx -mmmx -msse -mstackrealign -I$(uinc) -I$(kinc) -c -g -MMD -MP

# 自动收集用户公共库源文件
PUB_C_SRCS		= $(wildcard usr/pub/*.c)
PUB_ASM_SRCS	= $(wildcard usr/pub/*.asm)
PUB_OBJS		= $(patsubst usr/pub/%.c, target/usr/pub/%.o, $(PUB_C_SRCS)) \
				  $(patsubst usr/pub/%.asm, target/usr/pub/%.o, $(PUB_ASM_SRCS))

# 自动收集用户程序目录（排除 pub）
EXCLUDE_SUBDIRS = usr/pub/ usr/include/
USER_SUBDIRS    = $(filter-out $(EXCLUDE_SUBDIRS), $(wildcard usr/*/))
USER_PROGS		= $(notdir $(patsubst %/, %, $(USER_SUBDIRS)))
USER_ELFS		= $(addprefix target/, $(USER_PROGS))

# 内核源文件
c_srcs			= $(shell find src -name "*.c")
u_c_srcs		= $(shell find usr -name "*.c")
asm_objs		= target/boot.o
c_objs			= $(patsubst src/%.c, target/%.o, $(c_srcs))
objs			= $(asm_objs) $(c_objs)
target_elf		= target/kernel.elf
target			= target/kernel.bin
img				= target/hdd.img

-include $(c_objs:.o=.d) $(patsubst usr/%.c,target/usr/%.d,$(u_c_srcs))

# 内核编译规则
$(target_elf): $(objs)
	$(ld) -m elf_x86_64 -Map target/kernel.map -g -T linker.ld -o $@ $^

$(target): $(target_elf)
	$(objcopy) -O binary -S $^ $@

target/boot.o: src/boot.asm include/pm.inc
	@mkdir -p $(dir $@)
	$(nasm) -f elf64 -g -I$(kinc) -o $@ $<

# 通用编译规则：处理 usr/ 下所有 .c 和 .asm 文件（包括 pub 和各个程序目录）
target/usr/%.o: usr/%.c
	@mkdir -p $(dir $@)
	$(gcc) $@ $(u_cflags) $<

target/usr/%.o: usr/%.asm
	@mkdir -p $(dir $@)
	$(nasm) -f elf64 -g -o $@ $^

# 内核 C 文件编译规则
# 先只优化显示模块的像素循环；其他内核代码仍按原选项编译。
target/view/view.o: gcc = gcc -O2 -o
target/view/view.o: makefile

target/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(gcc) $@ $(k_cflags) $<

# 为每个用户程序生成链接规则
define PROGRAM_template
$(1)_SRCS_C   = $$(wildcard usr/$(1)/*.c)
$(1)_SRCS_ASM = $$(wildcard usr/$(1)/*.asm)
$(1)_OBJS     = $$(patsubst usr/$(1)/%.c, target/usr/$(1)/%.o, $$($(1)_SRCS_C)) \
                $$(patsubst usr/$(1)/%.asm, target/usr/$(1)/%.o, $$($(1)_SRCS_ASM))
target/$(1): $$($(1)_OBJS) $(PUB_OBJS)
	@mkdir -p $$(dir $$@)
	$$(ld) -m elf_x86_64 --entry=main -o $$@ $$^
endef

$(foreach prog, $(USER_PROGS), $(eval $(call PROGRAM_template,$(prog))))

# 构建带 MBR、GRUB 和 ext2 分区的 raw 硬盘镜像
$(img): $(target_elf) $(USER_ELFS) grub.cfg makeiso.sh
	bash ./makeiso.sh $(USER_ELFS)

# 编译内核和用户程序，并打包到镜像
all: $(target) $(img)

clean:
	rm -rf target
	mkdir target

run: all
	qemu-system-x86_64 -smp 4 -m 4096 -vga std -serial stdio -monitor none -device ahci,id=ahci -drive file=$(img),if=none,id=disk0,format=raw -device ide-hd,drive=disk0,bus=ahci.0

run_headless: all
	qemu-system-x86_64 -smp 4 -m 4096 -display none -serial stdio -monitor none -device ahci,id=ahci -drive file=$(img),if=none,id=disk0,format=raw -device ide-hd,drive=disk0,bus=ahci.0

target/ahci-scratch.img:
	@mkdir -p $(dir $@)
	truncate -s 0 $@
	truncate -s 16M $@
	printf 'OSX64-AHCI-SCRATCH-2026' | dd of=$@ bs=1 conv=notrunc status=none

run_headless_scratch: all target/ahci-scratch.img
	qemu-system-x86_64 -smp 4 -m 4096 -display none -serial stdio -monitor none -device ahci,id=ahci -drive file=$(img),if=none,id=disk0,format=raw -device ide-hd,drive=disk0,bus=ahci.0 -drive file=target/ahci-scratch.img,if=none,id=disk1,format=raw -device ide-hd,drive=disk1,bus=ahci.1

rerun:
	qemu-system-x86_64 -smp 4 -m 4096 -vga std -serial stdio -monitor none -device ahci,id=ahci -drive file=$(img),if=none,id=disk0,format=raw -device ide-hd,drive=disk0,bus=ahci.0

usb_rerun:
	qemu-system-x86_64 -smp 4 -m 4096 -vga std -device ahci,id=ahci -drive file=$(img),if=none,id=disk0,format=raw -device ide-hd,drive=disk0,bus=ahci.0 \
	-drive file=usb_extended.img,if=none,id=disk1,format=raw -device ide-hd,drive=disk1,bus=ahci.1 \
	-device usb-ehci,id=ehci -drive if=none,id=myusb,file=extended.img,format=raw -device usb-storage,drive=myusb,bus=ehci.0
#	-device piix3-usb-uhci,id=usb-uhci -drive if=none,id=myusb,file=extended.img,format=raw -device usb-storage,drive=myusb,bus=usb-uhci.0 \

test: all
	qemu-system-x86_64 -s -S -smp 4 -m 4096 -vga std -serial stdio -monitor none -device ahci,id=ahci -drive file=$(img),if=none,id=disk0,format=raw -device ide-hd,drive=disk0,bus=ahci.0

copy: $(target_elf)
	@test -n "$(PARTITION)" || { echo "Usage: make copy PARTITION=/dev/your-partition" >&2; exit 1; }
	@test -b "$(PARTITION)" || { echo "Not a block device: $(PARTITION)" >&2; exit 1; }
	@mount_dir=$$(mktemp -d); \
	  sudo mount "$(PARTITION)" "$$mount_dir" || { rmdir "$$mount_dir"; exit 1; }; \
	  sudo cp "$(target_elf)" "$$mount_dir/boot/kernel.elf"; result=$$?; \
	  sudo umount "$$mount_dir" || result=1; \
	  rmdir "$$mount_dir" || result=1; \
	  exit $$result
	sync

.PHONY: run run_headless run_headless_scratch all clean test rerun usb_rerun copy

