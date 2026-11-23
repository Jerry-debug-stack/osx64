MINIZ_DIR := usr/osctl/vendor/miniz
GZIP_MINIZ_FLAGS := -DNDEBUG -DMINIZ_NO_STDIO -DMINIZ_NO_TIME -DMINIZ_NO_ARCHIVE_APIS -DMINIZ_NO_ZLIB_APIS -DMINIZ_NO_MALLOC
# gzip compiles the vendor source for the native ABI; osctl has its own
# newlib tinfl.o so neither package supplies the other's compile flags.
$(USER_OBJ_DIR)/gzip/gzip.o $(USER_OBJ_DIR)/osctl/vendor/miniz/miniz_tdef.o $(USER_OBJ_DIR)/osctl/vendor/miniz/miniz_tinfl.o $(USER_OBJ_DIR)/osctl/vendor/miniz/miniz.o: u_cflags += $(GZIP_MINIZ_FLAGS)
$(USER_OBJ_DIR)/osctl/vendor/miniz/miniz_tinfl.o: u_cflags += -DMINIZ_NO_DEFLATE_APIS
$(eval $(call user_program,gzip,usr/gzip/gzip.c $(MINIZ_DIR)/miniz_tdef.c $(MINIZ_DIR)/miniz_tinfl.c $(MINIZ_DIR)/miniz.c,os/bin/gzip,gzip))

# osctl installs the shared license when both packages are selected.
ifeq ($(filter osctl,$(PACKAGES)),)
$(STAGE_SYSTEM)/os/licenses/miniz-LICENSE: $(MINIZ_DIR)/LICENSE usr/gzip/Makefile $(STAGE_READY)
	@mkdir -p $(dir $@)
	cp -- $< $@
PACKAGE_INSTALLED += $(STAGE_SYSTEM)/os/licenses/miniz-LICENSE
endif
