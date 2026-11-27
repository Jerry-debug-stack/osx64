$(USER_PKG_DIR)/xzdec: usr/xzdec/build.sh usr/xzdec/config.site usr/xzdec/vendor/xz-5.8.1.tar.xz toolchain/native/target-cc.sh $(NEWLIB_LIBC) $(NEWLIB_LIBM) $(NEWLIB_OBJS) $(NEWLIB_FINI) $(USER_OBJ_DIR)/pub/sysapi.o usr/xzdec/Makefile
	@OSX_SRC_ROOT="$(abspath .)" OSX_USER_OBJ_DIR="$(abspath $(USER_OBJ_DIR))" \
	 OSX_NEWLIB_PREFIX="$(abspath $(NEWLIB_PREFIX))" OSX_GCC_INCLUDE="$(GCC_INCLUDE)" \
	 OSX_LIBGCC="$(NEWLIB_LIBGCC)" OSX_VENDOR_BUILD_DIR="$(abspath $(USER_PKG_DIR)/xzdec-build)" \
	 OSX_VENDOR_OUTPUT="$(abspath $@)" sh usr/xzdec/build.sh
$(STAGE_SYSTEM)/os/bin/xzdec: $(USER_PKG_DIR)/xzdec usr/xzdec/Makefile $(PRESET_FILE) $(STAGE_READY)
	@mkdir -p $(dir $@)
	cp -- $< $@
PACKAGE_INSTALLED += $(STAGE_SYSTEM)/os/bin/xzdec
$(eval $(call package_file,usr/xzdec/COPYING.0BSD,os/licenses/xzdec-0BSD,xzdec))
