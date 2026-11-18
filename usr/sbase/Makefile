SBASE_INCLUDE := -Iusr/sbase/vendor
SBASE_PORT := usr/sbase/port.c
SBASE_WRITE := usr/sbase/vendor/libutil/writeall.c

$(eval $(call posix_program,cat,usr/sbase/vendor/cat.c usr/sbase/vendor/libutil/concat.c $(SBASE_PORT) $(SBASE_WRITE),os/bin/cat,sbase,$(SBASE_INCLUDE)))
$(eval $(call posix_program,tee,usr/sbase/vendor/tee.c $(SBASE_PORT) $(SBASE_WRITE),os/bin/tee,sbase,$(SBASE_INCLUDE)))
$(eval $(call posix_program,head,usr/sbase/vendor/head.c usr/sbase/vendor/libutil/fshut.c $(SBASE_PORT),os/bin/head,sbase,$(SBASE_INCLUDE)))
$(eval $(call posix_program,echo,usr/sbase/vendor/echo.c usr/sbase/vendor/libutil/putword.c usr/sbase/vendor/libutil/fshut.c $(SBASE_PORT),os/bin/echo,sbase,$(SBASE_INCLUDE)))
SBASE_UTF := usr/sbase/vendor/libutf/rune.c usr/sbase/vendor/libutf/runetype.c \
             usr/sbase/vendor/libutf/isspacerune.c usr/sbase/vendor/libutf/fgetrune.c
$(eval $(call posix_program,wc,usr/sbase/vendor/wc.c $(SBASE_UTF) usr/sbase/vendor/libutil/fshut.c $(SBASE_PORT),os/bin/wc,sbase,$(SBASE_INCLUDE)))
$(eval $(call posix_program,tail,usr/sbase/vendor/tail.c usr/sbase/vendor/libutf/rune.c usr/sbase/vendor/libutil/concat.c $(SBASE_PORT) $(SBASE_WRITE),os/bin/tail,sbase,$(SBASE_INCLUDE)))
