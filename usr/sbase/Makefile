SBASE_INCLUDE := -Iusr/sbase/vendor
SBASE_COMMON := usr/sbase/port.c usr/sbase/vendor/libutil/writeall.c

$(eval $(call posix_program,cat,usr/sbase/vendor/cat.c usr/sbase/vendor/libutil/concat.c $(SBASE_COMMON),os/bin/cat,sbase,$(SBASE_INCLUDE)))
$(eval $(call posix_program,tee,usr/sbase/vendor/tee.c $(SBASE_COMMON),os/bin/tee,sbase,$(SBASE_INCLUDE)))
