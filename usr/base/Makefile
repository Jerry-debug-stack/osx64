# One package can install several independently linked commands.
ifndef BASE_VERSION
$(error Preset selecting base must define BASE_VERSION)
endif

$(eval $(call user_program,ls,usr/base/ls.c,os/ls,base))
$(eval $(call user_program,lsblk,usr/base/lsblk.c usr/base/sysinfo.c,os/lsblk,base))
$(eval $(call user_program,lspci,usr/base/lspci.c usr/base/sysinfo.c,os/lspci,base))
$(eval $(call user_program,lsusb,usr/base/lsusb.c usr/base/sysinfo.c,os/lsusb,base))
$(eval $(call user_program,date,usr/base/date.c,os/date,base))
$(eval $(call user_program,cat,usr/base/cat.c,os/cat,base))
$(eval $(call user_program,sleep,usr/base/sleep.c,os/sleep,base))
$(eval $(call user_program,head,usr/base/head.c usr/base/textutil.c,os/head,base))
$(eval $(call user_program,tail,usr/base/tail.c usr/base/textutil.c,os/tail,base))
$(eval $(call user_program,grep,usr/base/grep.c usr/base/textutil.c,os/grep,base))
$(eval $(call user_program,hexdump,usr/base/hexdump.c usr/base/textutil.c,os/hexdump,base))
$(eval $(call user_program,test,usr/base/test.c,os/test,base))
$(eval $(call user_program,clear,usr/base/clear.c,os/clear,base))
$(eval $(call user_program,whoami,usr/base/whoami.c,os/whoami,base))
$(eval $(call user_program,mkdir,usr/base/mkdir.c,os/mkdir,base))
$(eval $(call user_program,rmdir,usr/base/rmdir.c,os/rmdir,base))
$(eval $(call user_program,touch,usr/base/touch.c,os/touch,base))
$(eval $(call user_program,rm,usr/base/rm.c,os/rm,base))
$(eval $(call user_program,mv,usr/base/mv.c,os/mv,base))
$(eval $(call user_program,file_info,usr/base/file_info.c,os/file_info,base))
$(eval $(call user_program,cp,usr/base/cp.c,os/cp,base))
$(eval $(call user_program,sync,usr/base/sync.c,os/sync,base))
$(eval $(call user_program,truncate,usr/base/truncate.c,os/truncate,base))
$(eval $(call user_program,reboot,usr/base/reboot.c usr/service/common.c,os/reboot,base))
$(eval $(call user_program,poweroff,usr/base/poweroff.c usr/service/common.c,os/poweroff,base))

# Preset-specific installed data does not require relinking the commands.
$(STAGE_SYSTEM)/os/etc/base-version: usr/base/Makefile $(PRESET_FILE) $(STAGE_READY)
	@mkdir -p $(dir $@)
	@printf '%s\n' '$(BASE_VERSION)' > $@

PACKAGE_INSTALLED += $(STAGE_SYSTEM)/os/etc/base-version
