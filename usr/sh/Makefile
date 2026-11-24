# Dash 0.5.12, configured for osx64/newlib without libedit.  Generated
# sources and config.h are included, so the normal build needs no Autoconf.
DASH_DIR := usr/sh/vendor/dash/src
DASH_SOURCES := $(addprefix $(DASH_DIR)/, \
    alias.c arith_yacc.c arith_yylex.c cd.c error.c eval.c exec.c expand.c \
    histedit.c input.c jobs.c mail.c main.c memalloc.c miscbltin.c \
    mystring.c options.c parser.c redir.c show.c trap.c output.c \
    bltin/printf.c system.c bltin/test.c bltin/times.c var.c \
    builtins.c init.c nodes.c signames.c syntax.c)
DASH_INCLUDES := -I$(DASH_DIR) -include usr/sh/vendor/dash/config.h \
    -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L -DBSD=1 -DSHELL
$(eval $(call newlib_program,sh,$(DASH_SOURCES),os/bin/sh,sh,$(DASH_INCLUDES)))

$(eval $(call package_file,usr/sh/vendor/dash/COPYING,os/licenses/dash-COPYING,sh))
