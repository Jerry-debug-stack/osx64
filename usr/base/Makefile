# One package can install several independently linked commands.
ifndef BASE_VERSION
$(error Preset selecting base must define BASE_VERSION)
endif

$(eval $(call user_program,lsblk,usr/base/lsblk.c usr/base/sysinfo.c,os/bin/lsblk,base))
$(eval $(call user_program,lspci,usr/base/lspci.c usr/base/sysinfo.c,os/bin/lspci,base))
$(eval $(call user_program,lsusb,usr/base/lsusb.c usr/base/sysinfo.c,os/bin/lsusb,base))
$(eval $(call user_program,hexdump,usr/base/hexdump.c usr/base/textutil.c,os/bin/hexdump,base))
$(eval $(call user_program,clear,usr/base/clear.c,os/bin/clear,base))
$(eval $(call user_program,dmesg,usr/base/dmesg.c,os/bin/dmesg,base))
$(eval $(call user_program,file_info,usr/base/file_info.c,os/bin/file_info,base))
$(eval $(call user_program,truncate,usr/base/truncate.c,os/bin/truncate,base))
$(eval $(call user_program,reboot,usr/base/reboot.c usr/service/common.c,os/bin/reboot,base))
$(eval $(call user_program,poweroff,usr/base/poweroff.c usr/service/common.c,os/bin/poweroff,base))
$(eval $(call newlib_program,tarx,usr/base/tarx.c,os/bin/tarx,base))

# Preset-specific installed data does not require relinking the commands.
$(STAGE_SYSTEM)/os/etc/base-version: usr/base/Makefile $(PRESET_FILE) $(STAGE_READY)
	@mkdir -p $(dir $@)
	@printf '%s\n' '$(BASE_VERSION)' > $@

PACKAGE_INSTALLED += $(STAGE_SYSTEM)/os/etc/base-version
$(eval $(call user_program,locktest,usr/base/locktest.c,os/bin/locktest,base))
