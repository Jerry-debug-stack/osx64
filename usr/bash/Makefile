$(eval $(call user_program,bash,usr/bash/bash.c usr/bash/shell_parse.c usr/bash/shell_readline.c usr/bash/shell_path.c usr/pub/input_line.c,os/bin/bash,bash))

# /bin/sh is a public executable path.  The PXE bundle loader accepts only
# regular files, so stage a second name rather than a symlink archive member.
$(STAGE_SYSTEM)/os/bin/sh: $(STAGE_SYSTEM)/os/bin/bash usr/bash/Makefile $(STAGE_READY)
	cp -- $< $@
PACKAGE_INSTALLED += $(STAGE_SYSTEM)/os/bin/sh

$(STAGE_SYSTEM)/os/etc/sh.conf: usr/bash/sh.conf usr/bash/Makefile $(PRESET_FILE) $(STAGE_READY)
	@mkdir -p $(dir $@)
	cp -- $< $@

PACKAGE_INSTALLED += $(STAGE_SYSTEM)/os/etc/sh.conf
