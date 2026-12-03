$(eval $(call user_program,serviced,usr/service/serviced.c usr/service/common.c,os/bin/serviced,service))
$(eval $(call user_program,svc,usr/service/svc.c usr/service/common.c,os/bin/svc,service))
$(eval $(call user_program,klogd,usr/service/klogd.c,os/bin/klogd,service))
$(eval $(call package_file,usr/service/klogd.service,os/etc/services/system/klogd.service,service))
SERVICE_UNITS += klogd
BOOT_SERVICES += klogd
