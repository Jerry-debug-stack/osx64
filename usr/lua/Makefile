LUA_CORE_C := $(addprefix usr/lua/vendor/,$(addsuffix .c,\
    lapi lcode lctype ldebug ldo ldump lfunc lgc llex lmem lobject \
    lopcodes lparser lstate lstring ltable ltm lundump lvm lzio))
LUA_CORE_OBJS := $(patsubst usr/%.c,$(USER_OBJ_DIR)/%.o,$(LUA_CORE_C))
$(LUA_CORE_OBJS): private u_cflags := -Iusr/lua/include $(u_cflags)
$(LUA_CORE_OBJS): usr/lua/Makefile
$(eval $(call user_program,lua,$(LUA_CORE_C) usr/lua/lua_os.c usr/lua/compat.c usr/pub/input_line.c,os/bin/lua,lua))
$(USER_PKG_DIR)/lua: $(USER_OBJ_DIR)/lua/jump.o

$(STAGE_SYSTEM)/os/licenses/lua-LICENSE: usr/lua/LICENSE usr/lua/Makefile $(STAGE_READY)
	@mkdir -p $(dir $@)
	cp -- $< $@
PACKAGE_INSTALLED += $(STAGE_SYSTEM)/os/licenses/lua-LICENSE
