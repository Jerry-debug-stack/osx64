$(eval $(call user_program,bash,usr/bash/bash.c usr/bash/shell_parse.c usr/bash/shell_readline.c usr/bash/shell_path.c usr/pub/input_line.c,os/bin/bash,bash))

$(STAGE_SYSTEM)/os/etc/sh.conf: usr/bash/sh.conf usr/bash/Makefile $(PRESET_FILE) $(STAGE_READY)
	@mkdir -p $(dir $@)
	cp -- $< $@

PACKAGE_INSTALLED += $(STAGE_SYSTEM)/os/etc/sh.conf
