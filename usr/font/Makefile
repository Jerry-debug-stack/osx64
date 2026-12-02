FONT_GENERATOR := $(USER_PKG_DIR)/gen_font
FONT_BITMAP := $(USER_PKG_DIR)/unifont-bmp.bin

$(FONT_GENERATOR): usr/font/gen_font.c
	@mkdir -p $(dir $@)
	$(gcc) $@ -Wall -Wextra $<

$(FONT_BITMAP): usr/font/unifont-18.0.02.hex.gz $(FONT_GENERATOR)
	gzip -dc $< | $(FONT_GENERATOR) $@

$(STAGE_SYSTEM)/os/share/fonts/unifont-bmp.bin: $(FONT_BITMAP) $(STAGE_READY)
	@mkdir -p $(dir $@)
	cp -- $< $@
PACKAGE_INSTALLED += $(STAGE_SYSTEM)/os/share/fonts/unifont-bmp.bin

$(eval $(call package_file,usr/font/OFL-1.1.txt,os/licenses/unifont-OFL-1.1.txt,font))
