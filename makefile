.DEFAULT_GOAL := all
.DELETE_ON_ERROR:

# Explicit host-side source preparation; never part of the OS image build.
.PHONY: get_srcs
get_srcs:
	sh toolchain/native/get-srcs.sh

# Run on the Linux development host before copying the repository to osx64.
.PHONY: prepare-target-sources
prepare-target-sources:
	SRC_PACKAGES='gcc binutils newlib gmp mpfr mpc make nasm mawk grub' \
		sh toolchain/native/get-srcs.sh

.PHONY: target-source-bundle
target-source-bundle: prepare-target-sources
	$(MAKE) grub-kit
	sh toolchain/native/pack-target-sources.sh

nasm            = nasm
ld              = ld
gcc             = gcc -O2 -o
objcopy         = objcopy

# KVM is the default local run path; override QEMU_ACCEL=tcg QEMU_CPU=max
# on hosts where /dev/kvm is unavailable.
QEMU            ?= qemu-system-x86_64
QEMU_ACCEL      ?= kvm
QEMU_CPU        ?= host
QEMU_DEBUG_SOCK ?= /tmp/osx64-debug.sock
QEMU_DEBUG      = -chardev socket,id=dbg,path=$(QEMU_DEBUG_SOCK),server=on,wait=off -serial chardev:dbg
QEMU_RUN        = rm -f $(QEMU_DEBUG_SOCK); $(QEMU) -accel $(QEMU_ACCEL) -cpu $(QEMU_CPU)
kinc            = include
uinc            = usr/include
GCC_INCLUDE := $(shell gcc -print-file-name=include)

k_cflags = -m64 -ffreestanding -nostdlib -nostdinc -isystem $(GCC_INCLUDE) -fno-builtin -fno-stack-protector -mcmodel=large -mno-red-zone -Wall -Wextra -I$(kinc) -c -g \
    -mgeneral-regs-only -mno-mmx -mno-sse -mno-sse2 -mno-avx -mno-80387 -MMD -MP
u_cflags = -m64 -ffreestanding -nostdlib -fno-builtin -fno-stack-protector -mcmodel=large -Wall -Wextra -mno-avx -mmmx -msse -mstackrealign -I$(uinc) -c -g -MMD -MP

# Flags and tools that affect shared build artifacts determine their cache key.
BUILD_CONFIG := o2-$(shell printf '%s\n' '$(k_cflags)' '$(u_cflags)' '$(nasm)' '$(ld)' '$(gcc)' '$(objcopy)' | sha256sum | cut -c1-12)
ABI_ASM_INC := target/build/$(BUILD_CONFIG)/abi.inc
ABI_GEN := target/build/$(BUILD_CONFIG)/host/gen_abi_asm
PRESET ?= default
# PXE target settings are versioned with the build that consumes them.
PXE_CONFIG ?= pxe/8570p.env
include $(PXE_CONFIG)
PXE_DIR ?=
PXE_USER_MODE ?= module
PXE_ROOT_UUID ?=
PXE_SOURCE_CONFIG ?= grub.cfg
ifneq ($(words $(PRESET)),1)
$(error PRESET must be one simple name)
endif
ifneq ($(PRESET),$(notdir $(PRESET)))
$(error PRESET must not contain a path)
endif
PRESET_FILE := usr/presets/$(PRESET).mk
ifeq ($(wildcard $(PRESET_FILE)),)
$(error Unknown preset: $(PRESET))
endif
include $(PRESET_FILE)

# Keep usr/pkglist as package names only. Reading it within make avoids
# depending on a child process while parsing a recursive native build.
ALL_PACKAGES := $(file <usr/pkglist)
ifneq ($(words $(ALL_PACKAGES)),$(words $(sort $(ALL_PACKAGES))))
$(error Duplicate package in usr/pkglist)
endif
ifneq ($(filter /% ../% %/../% %/.. %//%,$(ALL_PACKAGES) $(PACKAGES)),)
$(error Package path must stay inside usr)
endif
ifneq ($(filter-out $(ALL_PACKAGES),$(PACKAGES)),)
$(error Preset $(PRESET) selects an unlisted package: $(filter-out $(ALL_PACKAGES),$(PACKAGES)))
endif
ifneq ($(words $(PACKAGES)),$(words $(sort $(PACKAGES))))
$(error Duplicate package in preset $(PRESET))
endif
PACKAGE_MAKEFILES := $(addprefix usr/,$(addsuffix /Makefile,$(PACKAGES)))
ifeq ($(words $(PACKAGE_MAKEFILES)),$(words $(wildcard $(PACKAGE_MAKEFILES))))
else
$(error Selected package Makefile is missing)
endif

KERNEL_OBJ_DIR := target/build/$(BUILD_CONFIG)/kernel/obj
KERNEL_DIR := target/build/$(BUILD_CONFIG)/kernel
USER_OBJ_DIR := target/build/$(BUILD_CONFIG)/usr/obj
USER_PKG_DIR := target/build/$(BUILD_CONFIG)/usr/pkg
STAGE_DIR := target/stage/$(BUILD_CONFIG)/$(PRESET)
STAGE_BOOT := $(STAGE_DIR)/boot
STAGE_SYSTEM := $(STAGE_DIR)/system
STAGE_READY := $(STAGE_DIR)/.prepared
IMAGE := target/images/$(BUILD_CONFIG)/$(PRESET)/hdd.img
target_elf := $(KERNEL_DIR)/kernel.elf
target_bin := $(KERNEL_DIR)/kernel.bin
img := $(IMAGE)

KERNEL_C_SRCS := $(shell find src -name '*.c' | sort)
KERNEL_C_OBJS := $(patsubst src/%.c,$(KERNEL_OBJ_DIR)/%.o,$(KERNEL_C_SRCS))
KERNEL_OBJS := $(KERNEL_OBJ_DIR)/boot.o $(KERNEL_C_OBJS)
KERNEL_SOURCES_KEY := $(shell printf '%s\n' $(KERNEL_C_SRCS) | sha256sum | cut -c1-12)
KERNEL_SOURCES_MARKER := $(KERNEL_DIR)/sources-$(KERNEL_SOURCES_KEY).list
PUB_C_SRCS := usr/pub/io.c usr/pub/mem.c usr/pub/printf.c usr/pub/string.c usr/pub/env.c usr/pub/dirent.c
PUB_ASM_SRCS := usr/pub/sysapi.asm usr/pub/native_api.asm usr/pub/start.asm
PUB_OBJS := $(patsubst usr/%.c,$(USER_OBJ_DIR)/%.o,$(PUB_C_SRCS)) \
            $(patsubst usr/%.asm,$(USER_OBJ_DIR)/%.o,$(PUB_ASM_SRCS))


NEWLIB_PREFIX := target/sysroot/newlib
NEWLIB_BUILD_DIR := target/build/toolchain/newlib
NEWLIB_INCLUDE := $(NEWLIB_PREFIX)/include
NEWLIB_LIBC := $(NEWLIB_PREFIX)/lib/libc.a
NEWLIB_LIBM := $(NEWLIB_PREFIX)/lib/libm.a
NEWLIB_LIBGCC := $(shell gcc -print-libgcc-file-name)
NEWLIB_SOURCES := $(shell find toolchain/newlib/src-4.6.0 -type f | sort)
NEWLIB_CRT0 := $(USER_OBJ_DIR)/newlib/crt0.o
NEWLIB_CRTI := $(USER_OBJ_DIR)/newlib/crti.o
NEWLIB_CRTN := $(USER_OBJ_DIR)/newlib/crtn.o
NEWLIB_SYSCALLS := $(USER_OBJ_DIR)/newlib/syscalls.o
NEWLIB_OBJS := $(NEWLIB_CRT0) $(NEWLIB_CRTI) $(NEWLIB_SYSCALLS)
NEWLIB_FINI := $(NEWLIB_CRTN)
NEWLIB_USER_CFLAGS := -D__osx64__ -Iusr/newlib/include $(filter-out -I$(uinc),$(u_cflags))

$(NEWLIB_LIBC) $(NEWLIB_LIBM) $(NEWLIB_INCLUDE)/stdio.h &: $(NEWLIB_SOURCES) toolchain/newlib/build.sh toolchain/native/config-state.sh toolchain/native/sdk-profile.sh usr/newlib/include/sys/socket.h usr/newlib/include/sys/un.h usr/newlib/include/sys/mman.h
	BUILD_DIR="$(abspath $(NEWLIB_BUILD_DIR))" PREFIX="$(abspath $(NEWLIB_PREFIX))" sh toolchain/newlib/build.sh
	@test -s $(NEWLIB_LIBC) -a -s $(NEWLIB_LIBM) -a -s $(NEWLIB_INCLUDE)/stdio.h

$(NEWLIB_CRT0): usr/newlib/crt0.S makefile | $(STAGE_READY)
	@mkdir -p $(dir $@)
	$(nasm) -f elf64 -g -o $@ $<

$(NEWLIB_CRTI): usr/newlib/crti.S makefile | $(STAGE_READY)
	@mkdir -p $(dir $@)
	$(nasm) -f elf64 -g -o $@ $<

$(NEWLIB_CRTN): usr/newlib/crtn.S makefile | $(STAGE_READY)
	@mkdir -p $(dir $@)
	$(nasm) -f elf64 -g -o $@ $<

$(NEWLIB_SYSCALLS): usr/newlib/syscalls.c usr/include/uerror.h usr/include/exec_args.h usr/include/user_layout.h makefile $(NEWLIB_INCLUDE)/stdio.h | $(STAGE_READY)
	@mkdir -p $(dir $@)
	$(gcc) $@ -nostdinc -isystem $(NEWLIB_INCLUDE) -isystem $(GCC_INCLUDE) -Iusr/newlib/include $(u_cflags) $<

$(STAGE_READY): usr/pkglist $(PRESET_FILE) $(PACKAGE_MAKEFILES) makefile
	@rm -f -- $@
	@rm -rf -- $(STAGE_BOOT) $(STAGE_SYSTEM)
	@mkdir -p $(STAGE_BOOT) $(STAGE_SYSTEM)
	@touch $@

$(ABI_GEN): host/gen_abi_asm.c makefile
	@mkdir -p $(dir $@)
	$(gcc) $@ -std=c11 -Wall -Wextra $<

$(ABI_ASM_INC): usr/include/usyscall_nr.h usr/include/uerror.h $(ABI_GEN) src/syscall.c usr/pub/sysapi.asm src/boot.asm
	@mkdir -p $(dir $@)
	$(ABI_GEN) . $@

$(KERNEL_OBJ_DIR)/boot.o: src/boot.asm include/pm.inc $(ABI_ASM_INC) makefile
	@mkdir -p $(dir $@)
	$(nasm) -f elf64 -g -I$(kinc) -I$(dir $(ABI_ASM_INC)) -o $@ $<

$(KERNEL_SOURCES_MARKER):
	@mkdir -p $(dir $@)
	@printf '%s\n' $(KERNEL_C_SRCS) > $@

$(KERNEL_OBJ_DIR)/%.o: src/%.c makefile
	@mkdir -p $(dir $@)
	$(gcc) $@ $(k_cflags) $<

$(USER_OBJ_DIR)/%.o: usr/%.c makefile | $(STAGE_READY)
	@mkdir -p $(dir $@)
	$(gcc) $@ $(u_cflags) $<

$(USER_OBJ_DIR)/%.o: usr/%.asm $(ABI_ASM_INC) makefile | $(STAGE_READY)
	@mkdir -p $(dir $@)
	$(nasm) -f elf64 -g -I$(dir $(ABI_ASM_INC)) -o $@ $<

$(target_elf): $(KERNEL_OBJS) linker.ld $(KERNEL_SOURCES_MARKER)
	@mkdir -p $(dir $@)
	$(ld) -m elf_x86_64 -Map $(KERNEL_DIR)/kernel.map -g -T linker.ld -o $@ $(KERNEL_OBJS)

$(target_bin): $(target_elf)
	$(objcopy) -O binary -S $< $@

# Called from each selected package Makefile: name, C sources, system path, owner.
define user_program
USER_OBJS += $(patsubst usr/%.c,$(USER_OBJ_DIR)/%.o,$(2))
$(USER_PKG_DIR)/$(1): $(patsubst usr/%.c,$(USER_OBJ_DIR)/%.o,$(2)) $(PUB_OBJS) usr/$(4)/Makefile
	@mkdir -p $$(dir $$@)
	$$(ld) -m elf_x86_64 --entry=_user_start -o $$@ $$(filter-out usr/$(4)/Makefile,$$^)
$(STAGE_SYSTEM)/$(3): $(USER_PKG_DIR)/$(1) usr/$(4)/Makefile $(PRESET_FILE) $(STAGE_READY)
	@mkdir -p $$(dir $$@)
	cp -- $$< $$@
PACKAGE_INSTALLED += $(STAGE_SYSTEM)/$(3)
endef

# A newlib program links the static C library and our BSP objects.
# Arguments: name, C sources, system path, owner, extra include flags.
define newlib_program
USER_OBJS += $(patsubst usr/%.c,$(USER_OBJ_DIR)/%.o,$(2))
$(patsubst usr/%.c,$(USER_OBJ_DIR)/%.o,$(2)): private u_cflags := -nostdinc -isystem $(NEWLIB_INCLUDE) -isystem $(GCC_INCLUDE) $(NEWLIB_USER_CFLAGS) $(5)
$(patsubst usr/%.c,$(USER_OBJ_DIR)/%.o,$(2)): $(NEWLIB_INCLUDE)/stdio.h
$(USER_PKG_DIR)/$(1): $(patsubst usr/%.c,$(USER_OBJ_DIR)/%.o,$(2)) $(NEWLIB_OBJS) $(NEWLIB_FINI) $(USER_OBJ_DIR)/pub/sysapi.o $(6) $(NEWLIB_LIBC) $(NEWLIB_LIBM) $(NEWLIB_LIBGCC) usr/$(4)/Makefile
	@mkdir -p $$(dir $$@)
	$$(ld) -m elf_x86_64 --entry=_user_start -o $$@ \
	  $$(NEWLIB_OBJS) $(patsubst usr/%.c,$(USER_OBJ_DIR)/%.o,$(2)) \
	  $$(USER_OBJ_DIR)/pub/sysapi.o $(6) $$(NEWLIB_LIBM) $$(NEWLIB_LIBC) $$(NEWLIB_LIBGCC) $$(NEWLIB_FINI)
$(STAGE_SYSTEM)/$(3): $(USER_PKG_DIR)/$(1) usr/$(4)/Makefile $(PRESET_FILE) $(STAGE_READY)
	@mkdir -p $$(dir $$@)
	cp -- $$< $$@
PACKAGE_INSTALLED += $(STAGE_SYSTEM)/$(3)
endef

# Called by a package for versioned data, such as a system service unit.
# Arguments: source file, path relative to STAGE_SYSTEM, owner package.
define package_file
$(STAGE_SYSTEM)/$(2): $(1) usr/$(3)/Makefile $(PRESET_FILE) $(STAGE_READY)
	@mkdir -p $$(dir $$@)
	cp -- $$< $$@
PACKAGE_INSTALLED += $(STAGE_SYSTEM)/$(2)
endef

include $(PACKAGE_MAKEFILES)

ifneq ($(words $(PACKAGE_INSTALLED)),$(words $(sort $(PACKAGE_INSTALLED))))
$(error Two packages install to the same path)
endif
ifneq ($(filter-out $(STAGE_SYSTEM)/%,$(PACKAGE_INSTALLED)),)
$(error Package installation escapes the staged partitions)
endif
ifneq ($(words $(SERVICE_UNITS)),$(words $(sort $(SERVICE_UNITS))))
$(error Duplicate system service unit)
endif
ifneq ($(filter-out $(SERVICE_UNITS),$(BOOT_SERVICES)),)
$(error Boot service has no selected package unit: $(filter-out $(SERVICE_UNITS),$(BOOT_SERVICES)))
endif
-include $(KERNEL_C_OBJS:.o=.d) $(PUB_OBJS:.o=.d) $(USER_OBJS:.o=.d)

$(STAGE_BOOT)/kernels/fallback/kernel.elf: $(target_elf) $(STAGE_READY)
	@mkdir -p $(dir $@)
	cp -- $< $@

$(STAGE_BOOT)/grub/grub.cfg: grub.cfg $(STAGE_READY)
	@mkdir -p $(dir $@)
	cp -- $< $@

$(STAGE_BOOT)/osx64-boot.marker: $(STAGE_READY)
	@printf 'osx64 boot partition\n' > $@

# A release bundle carries the exact kernel built with its user programs.
$(STAGE_SYSTEM)/os/kernel.elf: $(target_elf) $(STAGE_READY)
	@mkdir -p $(dir $@)
	cp -- $< $@

$(STAGE_SYSTEM)/os/licenses/osx64-MIT: LICENSE $(STAGE_READY)
	@mkdir -p $(dir $@)
	cp -- $< $@
PACKAGE_INSTALLED += $(STAGE_SYSTEM)/os/licenses/osx64-MIT

SYSTEM_SERVICE_FILES := $(addprefix $(STAGE_SYSTEM)/os/etc/services/system/,$(addsuffix .service,$(SERVICE_UNITS)))
BOOT_SERVICE_LIST := $(STAGE_SYSTEM)/os/etc/services/boot.list
$(BOOT_SERVICE_LIST): $(SYSTEM_SERVICE_FILES) $(PRESET_FILE) $(STAGE_READY)
	@mkdir -p $(dir $@)
	@: > $@.tmp
	@set -eu; for unit in $(sort $(BOOT_SERVICES)); do \
	  case "$$unit" in *[!a-z0-9._-]*|'') echo "Invalid boot service: $$unit" >&2; exit 1;; esac; \
	  test -f "$(STAGE_SYSTEM)/os/etc/services/system/$$unit.service" || \
	    { echo "Missing boot service unit: $$unit" >&2; exit 1; }; \
	  printf '%s\n' "$$unit" >> $@.tmp; \
	done
	@mv -- $@.tmp $@

STAGED_FILES := $(STAGE_BOOT)/kernels/fallback/kernel.elf $(STAGE_BOOT)/grub/grub.cfg \
    $(STAGE_BOOT)/osx64-boot.marker $(STAGE_SYSTEM)/os/kernel.elf \
    $(PACKAGE_INSTALLED) $(BOOT_SERVICE_LIST)

# The PXE module supplies an OS_ROOT tree at /run/os during development boots.
USER_BOOT_BUNDLE := $(USER_PKG_DIR)/boot-bundle-$(PRESET).tar
PXE_BOOT_BUNDLE := $(if $(filter module,$(PXE_USER_MODE)),$(USER_BOOT_BUNDLE),)
$(USER_BOOT_BUNDLE): $(PACKAGE_INSTALLED) $(BOOT_SERVICE_LIST) $(STAGE_SYSTEM)/os/kernel.elf $(PRESET_FILE) $(STAGE_READY)
	@test -z "$(filter-out $(STAGE_SYSTEM)/os/%,$(PACKAGE_INSTALLED))" || { \
  echo 'PXE user bundle currently supports only system/os package files' >&2; exit 1; }
	@mkdir -p $(dir $@)
	tar --format=ustar -cf $@.tmp -C $(STAGE_SYSTEM) os
	mv -- $@.tmp $@

.PHONY: user-bundle pxe-stage
user-bundle: $(USER_BOOT_BUNDLE)

pxe-stage: $(target_elf) $(PXE_BOOT_BUNDLE) $(PXE_SOURCE_CONFIG) pxe_stage.sh
	@test -n "$(PXE_DIR)" || { echo 'Set PXE_DIR in $(PXE_CONFIG)' >&2; exit 2; }
	@test -n "$(PXE_ROOT_UUID)" || { echo 'Set PXE_ROOT_UUID in $(PXE_CONFIG); refusing to use the install-image UUID' >&2; exit 2; }
	bash ./pxe_stage.sh $(target_elf) "$(if $(PXE_BOOT_BUNDLE),$(PXE_BOOT_BUNDLE),-)" "$(PXE_SOURCE_CONFIG)" "$(PXE_DIR)" "$(PXE_USER_MODE)" "$(PXE_ROOT_UUID)"

IMAGE_LAYOUT := $(STAGE_DIR)/image-layout
IMAGE_LAYOUT_READY := $(IMAGE_LAYOUT)/.ready
$(IMAGE_LAYOUT_READY): $(STAGED_FILES) makefile
	@rm -rf -- $(IMAGE_LAYOUT)
	@mkdir -p $(IMAGE_LAYOUT)/boot $(IMAGE_LAYOUT)/system/os/fallback
	@mkdir -p $(IMAGE_LAYOUT)/system/etc $(IMAGE_LAYOUT)/system/var \
		$(IMAGE_LAYOUT)/system/home/root $(IMAGE_LAYOUT)/system/opt \
		$(IMAGE_LAYOUT)/system/local/bin $(IMAGE_LAYOUT)/system/local/lib
	cp -a -- $(STAGE_BOOT)/. $(IMAGE_LAYOUT)/boot/
	cp -a -- $(STAGE_SYSTEM)/os/. $(IMAGE_LAYOUT)/system/os/fallback/
	@touch $@

$(img): $(IMAGE_LAYOUT_READY) makeiso.sh
	@mkdir -p $(dir $@)
	bash ./makeiso.sh $(IMAGE_LAYOUT)/boot $(IMAGE_LAYOUT)/system $@

# A separate image built with the pinned GRUB source kit, leaving normal `all` unchanged.
GRUB_KIT_STAMP := target/toolchain/grub/2.16/.ready
GRUB_IMAGE := target/images/$(BUILD_CONFIG)/$(PRESET)/hdd-grub.img
$(GRUB_IMAGE): $(IMAGE_LAYOUT_READY) $(GRUB_KIT_STAMP) makeiso.sh
	@mkdir -p $(dir $@)
	UNIQUE_SYSTEM_UUID=1 GRUB_HOST_PREFIX="$(abspath target/build/toolchain/grub/host-install)" \
		bash ./makeiso.sh $(IMAGE_LAYOUT)/boot $(IMAGE_LAYOUT)/system $@

.PHONY: image-grub-kit
image-grub-kit: $(GRUB_IMAGE)

# EFI loader is bound to the installed BOOT UUID, which may differ from the
# image made by `all`. Request it explicitly after partitioning the target.
EFI_OUTPUT ?= target/build/$(BUILD_CONFIG)/grub/BOOTX64.EFI
.PHONY: efi-boot-file
efi-boot-file:
	@test -n "$(BOOT_UUID)" || { echo 'Set BOOT_UUID=<uuid>' >&2; exit 2; }
	sh toolchain/grub/build-efi.sh "$(BOOT_UUID)" "$(EFI_OUTPUT)"

# The installer consumes only the repository-local SDK staging tree.
override SDK_PACKAGE_DIR := $(abspath sdk/root/opt/osx64-sdk/v2)
INSTALLER_IMAGE := target/images/$(BUILD_CONFIG)/$(PRESET)/hdd-installer.img
.PHONY: sdk-runtime sdk
sdk-runtime: $(NEWLIB_LIBC) $(NEWLIB_LIBM) $(NEWLIB_CRT0) $(NEWLIB_CRTI) $(NEWLIB_CRTN) $(NEWLIB_SYSCALLS) $(USER_OBJ_DIR)/pub/sysapi.o

sdk: sdk-runtime
	SDK_USER_OBJ_DIR="$(abspath $(USER_OBJ_DIR))" sh toolchain/native/build-from-src.sh

# These entry points run on osx64 with prepared source trees and the seed SDK.
# The guard lives in the recipe so Linux cannot silently use host tools.
.PHONY: target-sdk target-stage target-build
target-sdk:
	SDK_USER_OBJ_DIR="$(abspath $(USER_OBJ_DIR))" \
		sh toolchain/native/build-on-target.sh sdk

target-stage:
	sh toolchain/native/build-on-target.sh stage "$(IMAGE_LAYOUT_READY)"

target-build:
	$(MAKE) target-sdk
	$(MAKE) target-stage

.PHONY: target-stage-path
target-stage-path:
	@printf '%s\n' '$(abspath $(IMAGE_LAYOUT))'

.PHONY: installer-image
installer-image: $(IMAGE_LAYOUT_READY) $(GRUB_KIT_STAMP) sdk makeiso.sh toolchain/native/assemble-installer.sh
	@test -x "$(SDK_PACKAGE_DIR)/bin/gcc" || \
		{ echo 'SDK missing in sdk/root; see docs/install/01-installer-image.md' >&2; exit 2; }
	sh toolchain/native/assemble-installer.sh "$(SDK_PACKAGE_DIR)" \
		"$(abspath $(IMAGE_LAYOUT))" "$(abspath target/toolchain/grub/2.16)" \
		"$(abspath target/build/toolchain/grub/host-install)" \
		"$(abspath $(INSTALLER_IMAGE))"

.PHONY: installer-image-path
installer-image-path:
	@printf '%s\n' '$(abspath $(INSTALLER_IMAGE))'

# Compact transfer artifact for writing the raw image from a running target.
$(GRUB_IMAGE).xz: $(GRUB_IMAGE)
	@xz -1 -c -- $< > $@.tmp
	@mv -- $@.tmp $@

.PHONY: image-grub-kit-xz
image-grub-kit-xz: $(GRUB_IMAGE).xz

all: $(target_bin) $(img)

.PHONY: newlib
# Explicit component rebuilds always compare their configusing with the last
# successful configure; an unchanged configuration retains incremental make.
newlib:
	BUILD_DIR="$(abspath $(NEWLIB_BUILD_DIR))" PREFIX="$(abspath $(NEWLIB_PREFIX))" sh toolchain/newlib/build.sh

# Optional GRUB BIOS kit; it is independent of the normal OS image build.
GRUB_SOURCE_READY := target/sdk-sources/src/grub-2.16/.osx64-source-ready
$(GRUB_SOURCE_READY):
	@echo 'Prepare GRUB first: SRC_PACKAGES=grub make get_srcs' >&2
	@exit 2

.PHONY: FORCE_GRUB_CONFIG
FORCE_GRUB_CONFIG:

$(GRUB_KIT_STAMP): FORCE_GRUB_CONFIG $(GRUB_SOURCE_READY) toolchain/grub/build-kit.sh toolchain/native/config-state.sh \
    toolchain/grub/cross-gcc.sh toolchain/native/grub-mkcore.c \
    usr/newlib/include/termios.h usr/newlib/include/sys/ioctl.h \
    $(NEWLIB_LIBC) $(NEWLIB_LIBM) \
    $(NEWLIB_CRT0) $(NEWLIB_SYSCALLS) $(USER_OBJ_DIR)/pub/sysapi.o
	GRUB_CRT0="$(abspath $(NEWLIB_CRT0))" \
	GRUB_SYSCALLS="$(abspath $(NEWLIB_SYSCALLS))" \
	GRUB_SYSAPI="$(abspath $(USER_OBJ_DIR)/pub/sysapi.o)" \
	sh toolchain/grub/build-kit.sh

.PHONY: grub-kit
grub-kit: $(GRUB_KIT_STAMP)

clean:
	rm -rf target

run: all
	$(QEMU_RUN) -smp 5 -m 4096 -vga std -serial stdio -monitor none -device ahci,id=ahci -drive file=$(img),if=none,id=disk0,format=raw -device ide-hd,drive=disk0,bus=ahci.0 $(QEMU_DEBUG)

run_headless: all
	$(QEMU_RUN) -smp 5 -m 4096 -display none -serial stdio -monitor none -device ahci,id=ahci -drive file=$(img),if=none,id=disk0,format=raw -device ide-hd,drive=disk0,bus=ahci.0 $(QEMU_DEBUG)

target/ahci-scratch.img:
	@mkdir -p $(dir $@)
	truncate -s 0 $@
	truncate -s 16M $@
	printf 'OSX64-AHCI-SCRATCH-2026' | dd of=$@ bs=1 conv=notrunc status=none

run_headless_scratch: all target/ahci-scratch.img
	$(QEMU_RUN) -smp 5 -m 4096 -display none -serial stdio -monitor none -device ahci,id=ahci -drive file=$(img),if=none,id=disk0,format=raw -device ide-hd,drive=disk0,bus=ahci.0 -drive file=target/ahci-scratch.img,if=none,id=disk1,format=raw -device ide-hd,drive=disk1,bus=ahci.1 $(QEMU_DEBUG)

rerun:
	$(QEMU_RUN) -smp 5 -m 4096 -vga std -serial stdio -monitor none -device ahci,id=ahci -drive file=$(img),if=none,id=disk0,format=raw -device ide-hd,drive=disk0,bus=ahci.0 $(QEMU_DEBUG)

usb_rerun:
	$(QEMU_RUN) -smp 5 -m 4096 -vga std -serial null $(QEMU_DEBUG) -device ahci,id=ahci -drive file=$(img),if=none,id=disk0,format=raw -device ide-hd,drive=disk0,bus=ahci.0 \
	-drive file=usb_extended.img,if=none,id=disk1,format=raw -device ide-hd,drive=disk1,bus=ahci.1 \
	-device usb-ehci,id=ehci -drive if=none,id=myusb,file=extended.img,format=raw -device usb-storage,drive=myusb,bus=ehci.0
#	-device piix3-usb-uhci,id=usb-uhci -drive if=none,id=myusb,file=extended.img,format=raw -device usb-storage,drive=myusb,bus=usb-uhci.0 \

copy: $(target_elf)
	@test -n "$(PARTITION)" || { echo "Usage: make copy PARTITION=/dev/your-partition" >&2; exit 1; }
	@test -b "$(PARTITION)" || { echo "Not a block device: $(PARTITION)" >&2; exit 1; }
	@mount_dir=$$(mktemp -d); \
	  sudo mount "$(PARTITION)" "$$mount_dir" || { rmdir "$$mount_dir"; exit 1; }; \
	  sudo mkdir -p "$$mount_dir/kernels/fallback" && \
	    sudo cp "$(target_elf)" "$$mount_dir/kernels/fallback/kernel.elf"; result=$$?; \
	  sudo umount "$$mount_dir" || result=1; \
	  rmdir "$$mount_dir" || result=1; \
	  exit $$result
	sync

.PHONY: run run_headless run_headless_scratch all clean rerun usb_rerun copy

