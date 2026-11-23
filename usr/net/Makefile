$(eval $(call user_program,ping,usr/net/ping.c usr/pub/dns.c,os/bin/ping,net))
$(eval $(call user_program,tftp,usr/net/tftp.c usr/pub/dns.c,os/bin/tftp,net))
$(eval $(call user_program,dhcp,usr/net/dhcp.c usr/net/network_control.c,os/bin/dhcp,net))
$(eval $(call user_program,netmanager,usr/net/netmanager.c,os/bin/netmanager,net))
$(eval $(call user_program,netctl,usr/net/netctl.c usr/net/network_control.c,os/bin/netctl,net))
$(eval $(call user_program,resolve,usr/net/resolve.c usr/pub/dns.c,os/bin/resolve,net))
$(eval $(call user_program,timesync,usr/net/timesync.c usr/pub/dns.c,os/bin/timesync,net))
$(eval $(call user_program,httpget,usr/net/httpget.c usr/net/http_response.c usr/pub/dns.c,os/bin/httpget,net))
TLS_VENDOR := usr/tls/vendor/mbedtls
TLS_SOURCES := $(filter-out $(TLS_VENDOR)/library/net_sockets.c $(TLS_VENDOR)/library/timing.c $(TLS_VENDOR)/library/psa_its_file.c $(TLS_VENDOR)/library/psa_crypto_storage.c,$(wildcard $(TLS_VENDOR)/library/*.c))
TLS_OBJECTS := $(patsubst usr/%.c,$(USER_OBJ_DIR)/%.o,$(TLS_SOURCES))
TLS_FLAGS := -I$(TLS_VENDOR)/include -I$(TLS_VENDOR)/library -Iusr/tls -DMBEDTLS_CONFIG_FILE='<tls_config.h>' -DMBEDTLS_TEST_PLATFORM_IS_NOT_UNIXLIKE -ffunction-sections -fdata-sections
$(TLS_OBJECTS) $(USER_OBJ_DIR)/tls/port.o $(USER_OBJ_DIR)/net/httpsget.o: u_cflags += $(TLS_FLAGS)
$(TLS_OBJECTS) $(USER_OBJ_DIR)/tls/port.o $(USER_OBJ_DIR)/net/httpsget.o: usr/tls/tls_config.h
$(USER_PKG_DIR)/libtls.a: $(TLS_OBJECTS)
	@mkdir -p $(dir $@)
	rm -f $@
	ar rcs $@ $^
$(eval $(call user_program,httpsget,usr/net/httpsget.c usr/net/http_response.c usr/pub/dns.c usr/tls/port.c,os/bin/httpsget,net))
TLS_LIBGCC := $(shell gcc -print-libgcc-file-name)
$(USER_PKG_DIR)/httpsget: $(USER_PKG_DIR)/libtls.a $(TLS_LIBGCC)
$(USER_PKG_DIR)/httpsget: ld = ld --gc-sections
$(eval $(call package_file,usr/tls/ca.pem,os/etc/ssl/certs/ca.pem,net))
$(eval $(call package_file,usr/tls/vendor/mbedtls/LICENSE,os/licenses/mbedtls-LICENSE,net))
$(eval $(call package_file,usr/net/netmanager.service,os/etc/services/system/netmanager.service,net))
$(eval $(call package_file,usr/net/default.conf,os/etc/network/default.conf,net))
$(eval $(call package_file,usr/net/timesync.service,os/etc/services/system/timesync.service,net))
SERVICE_UNITS += netmanager
SERVICE_UNITS += timesync
BOOT_SERVICES += netmanager
BOOT_SERVICES += timesync
$(eval $(call user_program,netecho,usr/net/netecho.c,os/bin/netecho,net))
$(eval $(call user_program,httpserve,usr/net/httpserve.c,os/bin/httpserve,net))
$(eval $(call user_program,udpecho,usr/net/udpecho.c,os/bin/udpecho,net))
