$(eval $(call user_program,ping,usr/net/ping.c usr/pub/dns.c,os/bin/ping,net))
$(eval $(call user_program,tftp,usr/net/tftp.c usr/pub/dns.c,os/bin/tftp,net))
$(eval $(call user_program,dhcp,usr/net/dhcp.c,os/bin/dhcp,net))
$(eval $(call user_program,netmanager,usr/net/netmanager.c,os/bin/netmanager,net))
$(eval $(call user_program,netctl,usr/net/netctl.c,os/bin/netctl,net))
$(eval $(call user_program,resolve,usr/net/resolve.c usr/pub/dns.c,os/bin/resolve,net))
$(eval $(call user_program,timesync,usr/net/timesync.c usr/pub/dns.c,os/bin/timesync,net))
$(eval $(call user_program,httpget,usr/net/httpget.c usr/net/http_response.c usr/pub/dns.c,os/bin/httpget,net))
$(eval $(call package_file,usr/net/netmanager.service,os/etc/services/system/netmanager.service,net))
$(eval $(call package_file,usr/net/timesync.service,os/etc/services/system/timesync.service,net))
SERVICE_UNITS += netmanager
SERVICE_UNITS += timesync
BOOT_SERVICES += netmanager
BOOT_SERVICES += timesync
$(eval $(call user_program,netecho,usr/net/netecho.c,os/bin/netecho,net))
$(eval $(call user_program,httpserve,usr/net/httpserve.c,os/bin/httpserve,net))
$(eval $(call user_program,udpecho,usr/net/udpecho.c,os/bin/udpecho,net))
