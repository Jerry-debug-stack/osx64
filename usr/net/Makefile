$(eval $(call user_program,ping,usr/net/ping.c usr/pub/dns.c,os/ping,net))
$(eval $(call user_program,tftp,usr/net/tftp.c usr/pub/dns.c,os/tftp,net))
$(eval $(call user_program,dhcp,usr/net/dhcp.c,os/dhcp,net))
$(eval $(call user_program,netmanager,usr/net/netmanager.c,os/netmanager,net))
$(eval $(call user_program,netctl,usr/net/netctl.c,os/netctl,net))
$(eval $(call user_program,resolve,usr/net/resolve.c usr/pub/dns.c,os/resolve,net))
$(eval $(call user_program,timesync,usr/net/timesync.c usr/pub/dns.c,os/timesync,net))
$(eval $(call user_program,httpget,usr/net/httpget.c usr/net/http_response.c usr/pub/dns.c,os/httpget,net))
$(eval $(call package_file,usr/net/netmanager.service,os/etc/services/system/netmanager.service,net))
$(eval $(call package_file,usr/net/timesync.service,os/etc/services/system/timesync.service,net))
SERVICE_UNITS += netmanager
SERVICE_UNITS += timesync
BOOT_SERVICES += netmanager
BOOT_SERVICES += timesync
$(eval $(call user_program,netecho,usr/net/netecho.c,os/netecho,net))
$(eval $(call user_program,httpserve,usr/net/httpserve.c,os/httpserve,net))
$(eval $(call user_program,udpecho,usr/net/udpecho.c,os/udpecho,net))
