SSH_KEYGEN_CRYPTO := $(addprefix usr/ssh/vendor/tinyssh/,$(addsuffix .c,\
    cleanup crypto_hash_sha512_tinyssh crypto_sign_ed25519_tinyssh \
    crypto_verify_32 fe fe25519 ge25519 sc25519 \
    int8_optblocker int16_optblocker int32_optblocker int64_optblocker \
    uint8_optblocker uint16_optblocker uint32_optblocker uint64_optblocker))
SSH_KEYGEN_SRCS := usr/ssh/keygen.c usr/ssh/randombytes.c $(SSH_KEYGEN_CRYPTO)
SSH_SERVER_VENDOR := $(addprefix usr/ssh/vendor/tinyssh/,$(addsuffix .c,\
    buf byte cleanup crypto_dh_x25519 crypto_hash_sha256 \
    crypto_hash_sha512_tinyssh crypto_kem_sntrup761_tinyssh \
    crypto_kem_sntrup761x25519 crypto_onetimeauth_poly1305_tinyssh \
    crypto_scalarmult_curve25519 crypto_sign_ed25519_tinyssh \
    crypto_sort_uint32 crypto_stream_chacha20 crypto_verify_16 \
    crypto_verify_32 fe fe25519 ge25519 getln numtostr packet \
    packet_channel_open packet_channel_recv packet_channel_send packet_get \
    packet_global_request packet_hello packet_kex packet_kexdh packet_put \
    packet_recv packet_send packet_unimplemented packetparser randommod \
    sc25519 ssh sshcrypto sshcrypto_cipher sshcrypto_cipher_chachapoly \
    sshcrypto_kex sshcrypto_kex_curve25519 sshcrypto_kex_sntrup761x25519 \
    sshcrypto_key sshcrypto_key_ed25519 str stringparser trymlock writeall))
SSH_SERVER_PORT := $(addprefix usr/ssh/,$(addsuffix .c,\
    sshd auth sign randombytes transport portlib packet_auth channel \
    channel_request))
SSH_KEYGEN_VENDOR_OBJS := $(patsubst usr/%.c,$(USER_OBJ_DIR)/%.o,$(SSH_KEYGEN_CRYPTO))
SSH_SERVER_VENDOR_OBJS := $(patsubst usr/%.c,$(USER_OBJ_DIR)/%.o,$(SSH_SERVER_VENDOR))
SSH_SERVER_PORT_OBJS := $(patsubst usr/%.c,$(USER_OBJ_DIR)/%.o,$(SSH_SERVER_PORT))
SSH_VENDOR_OBJECTS := $(sort $(SSH_KEYGEN_VENDOR_OBJS) $(SSH_SERVER_VENDOR_OBJS))
SSH_TRANSPORT_VENDOR_OBJS := $(addprefix $(USER_OBJ_DIR)/ssh/vendor/tinyssh/,$(addsuffix .o,\
    getln packet_get packet_hello packet_recv packet_send writeall))
$(SSH_VENDOR_OBJECTS): private u_cflags := -Iusr/ssh/vendor/tinyssh -Iusr/ssh/vendor/tinyssh/cryptoint -ffunction-sections -fdata-sections $(u_cflags)
$(SSH_TRANSPORT_VENDOR_OBJS): private u_cflags := -Dread=ssh_read -Dwrite=ssh_write -Dpoll=ssh_poll -Iusr/ssh/vendor/tinyssh -Iusr/ssh/vendor/tinyssh/cryptoint -ffunction-sections -fdata-sections $(u_cflags)
$(SSH_VENDOR_OBJECTS): usr/ssh/Makefile
$(SSH_SERVER_PORT_OBJS): private u_cflags := -Iusr/ssh/vendor/tinyssh -Iusr/ssh/vendor/tinyssh/cryptoint -ffunction-sections -fdata-sections $(u_cflags)
$(SSH_SERVER_PORT_OBJS): usr/ssh/Makefile

$(eval $(call user_program,ssh-keygen,$(SSH_KEYGEN_SRCS),os/bin/ssh-keygen,ssh))

USER_OBJS += $(SSH_SERVER_VENDOR_OBJS) $(SSH_SERVER_PORT_OBJS)
$(USER_PKG_DIR)/sshd: $(SSH_SERVER_VENDOR_OBJS) $(SSH_SERVER_PORT_OBJS) $(PUB_OBJS)
	@mkdir -p $(dir $@)
	$(ld) -m elf_x86_64 --entry=_user_start --gc-sections -o $@ $^
$(STAGE_SYSTEM)/os/bin/sshd: $(USER_PKG_DIR)/sshd usr/ssh/Makefile $(PRESET_FILE) $(STAGE_READY)
	@mkdir -p $(dir $@)
	cp -- $< $@
PACKAGE_INSTALLED += $(STAGE_SYSTEM)/os/bin/sshd

$(eval $(call package_file,usr/ssh/vendor/tinyssh/LICENSE.md,os/licenses/tinyssh-LICENSE,ssh))
$(eval $(call package_file,usr/ssh/vendor/tinyssh/cryptoint/LICENSE,os/licenses/cryptoint-LICENSE,ssh))
$(eval $(call package_file,usr/ssh/sshd.service,os/etc/services/system/sshd.service,ssh))
SERVICE_UNITS += sshd
BOOT_SERVICES += sshd
