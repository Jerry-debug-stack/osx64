# One package can install several independently linked commands.
ifndef BASE_VERSION
$(error Preset selecting base must define BASE_VERSION)
endif

$(eval $(call user_program,ls,usr/base/ls.c,os/bin/ls,base))
$(eval $(call user_program,lsblk,usr/base/lsblk.c usr/base/sysinfo.c,os/bin/lsblk,base))
$(eval $(call user_program,lspci,usr/base/lspci.c usr/base/sysinfo.c,os/bin/lspci,base))
$(eval $(call user_program,lsusb,usr/base/lsusb.c usr/base/sysinfo.c,os/bin/lsusb,base))
$(eval $(call user_program,date,usr/base/date.c,os/bin/date,base))
$(eval $(call user_program,cat,usr/base/cat.c,os/bin/cat,base))
$(eval $(call user_program,sleep,usr/base/sleep.c,os/bin/sleep,base))
$(eval $(call user_program,head,usr/base/head.c usr/base/textutil.c,os/bin/head,base))
$(eval $(call user_program,tail,usr/base/tail.c usr/base/textutil.c,os/bin/tail,base))
$(eval $(call user_program,grep,usr/base/grep.c usr/base/textutil.c,os/bin/grep,base))
$(eval $(call user_program,hexdump,usr/base/hexdump.c usr/base/textutil.c,os/bin/hexdump,base))
$(eval $(call user_program,test,usr/base/test.c,os/bin/test,base))
$(eval $(call user_program,clear,usr/base/clear.c,os/bin/clear,base))
$(eval $(call user_program,whoami,usr/base/whoami.c,os/bin/whoami,base))
$(eval $(call user_program,mkdir,usr/base/mkdir.c,os/bin/mkdir,base))
$(eval $(call user_program,rmdir,usr/base/rmdir.c,os/bin/rmdir,base))
$(eval $(call user_program,touch,usr/base/touch.c,os/bin/touch,base))
$(eval $(call user_program,rm,usr/base/rm.c,os/bin/rm,base))
$(eval $(call user_program,mv,usr/base/mv.c,os/bin/mv,base))
$(eval $(call user_program,file_info,usr/base/file_info.c,os/bin/file_info,base))
$(eval $(call user_program,cp,usr/base/cp.c,os/bin/cp,base))
$(eval $(call user_program,sync,usr/base/sync.c,os/bin/sync,base))
$(eval $(call user_program,truncate,usr/base/truncate.c,os/bin/truncate,base))
$(eval $(call user_program,reboot,usr/base/reboot.c usr/service/common.c,os/bin/reboot,base))
$(eval $(call user_program,poweroff,usr/base/poweroff.c usr/service/common.c,os/bin/poweroff,base))

# Preset-specific installed data does not require relinking the commands.
$(STAGE_SYSTEM)/os/etc/base-version: usr/base/Makefile $(PRESET_FILE) $(STAGE_READY)
	@mkdir -p $(dir $@)
	@printf '%s\n' '$(BASE_VERSION)' > $@

PACKAGE_INSTALLED += $(STAGE_SYSTEM)/os/etc/base-version
