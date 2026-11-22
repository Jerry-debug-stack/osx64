$(USER_OBJ_DIR)/osctl/vendor/miniz/miniz_tinfl.o: u_cflags += -DNDEBUG -DMINIZ_NO_STDIO -DMINIZ_NO_TIME -DMINIZ_NO_DEFLATE_APIS -DMINIZ_NO_ARCHIVE_APIS -DMINIZ_NO_ZLIB_APIS -DMINIZ_NO_MALLOC
$(eval $(call user_program,osctl,usr/osctl/osctl.c usr/osctl/archive.c usr/osctl/vendor/miniz/miniz_tinfl.c,os/bin/osctl,osctl))

$(STAGE_SYSTEM)/os/licenses/miniz-LICENSE: usr/osctl/vendor/miniz/LICENSE usr/osctl/Makefile $(STAGE_READY)
	@mkdir -p $(dir $@)
	cp -- $< $@
PACKAGE_INSTALLED += $(STAGE_SYSTEM)/os/licenses/miniz-LICENSE
