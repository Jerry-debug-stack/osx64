$(eval $(call newlib_program,osctl,usr/osctl/osctl.c usr/osctl/archive.c usr/osctl/tinfl.c,os/bin/osctl,osctl))

$(STAGE_SYSTEM)/os/licenses/miniz-LICENSE: usr/osctl/vendor/miniz/LICENSE usr/osctl/Makefile $(STAGE_READY)
	@mkdir -p $(dir $@)
	cp -- $< $@
PACKAGE_INSTALLED += $(STAGE_SYSTEM)/os/licenses/miniz-LICENSE
