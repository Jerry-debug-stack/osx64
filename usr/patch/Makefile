$(USER_PKG_DIR)/patch: usr/patch/build.sh usr/patch/config.site usr/patch/osx64.patch usr/patch/vendor/patch-2.8.tar.xz toolchain/native/target-cc.sh $(NEWLIB_LIBC) $(NEWLIB_LIBM) $(NEWLIB_OBJS) $(NEWLIB_FINI) $(USER_OBJ_DIR)/pub/sysapi.o usr/patch/Makefile
	@OSX_SRC_ROOT="$(abspath .)" OSX_USER_OBJ_DIR="$(abspath $(USER_OBJ_DIR))" \
	 OSX_NEWLIB_PREFIX="$(abspath $(NEWLIB_PREFIX))" OSX_GCC_INCLUDE="$(GCC_INCLUDE)" \
	 OSX_LIBGCC="$(NEWLIB_LIBGCC)" OSX_VENDOR_BUILD_DIR="$(abspath $(USER_PKG_DIR)/patch-build)" \
	 OSX_VENDOR_OUTPUT="$(abspath $@)" sh usr/patch/build.sh
$(STAGE_SYSTEM)/os/bin/patch: $(USER_PKG_DIR)/patch usr/patch/Makefile $(PRESET_FILE) $(STAGE_READY)
	@mkdir -p $(dir $@)
	cp -- $< $@
PACKAGE_INSTALLED += $(STAGE_SYSTEM)/os/bin/patch
$(eval $(call package_file,usr/patch/COPYING,os/licenses/patch-COPYING,patch))
$(eval $(call package_file,usr/patch/README.UPSTREAM,os/licenses/patch-README,patch))
