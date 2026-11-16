SSH_KEYGEN_CRYPTO := $(addprefix usr/ssh/vendor/tinyssh/,$(addsuffix .c,\
    cleanup crypto_hash_sha512_tinyssh crypto_sign_ed25519_tinyssh \
    crypto_verify_32 fe fe25519 ge25519 sc25519 \
    int8_optblocker int16_optblocker int32_optblocker int64_optblocker \
    uint8_optblocker uint16_optblocker uint32_optblocker uint64_optblocker))
SSH_KEYGEN_SRCS := usr/ssh/keygen.c usr/ssh/randombytes.c $(SSH_KEYGEN_CRYPTO)
SSH_KEYGEN_VENDOR_OBJS := $(patsubst usr/%.c,$(USER_OBJ_DIR)/%.o,$(SSH_KEYGEN_CRYPTO))
$(SSH_KEYGEN_VENDOR_OBJS): private u_cflags := -Iusr/ssh/vendor/tinyssh/cryptoint $(u_cflags)

$(eval $(call user_program,ssh-keygen,$(SSH_KEYGEN_SRCS),os/ssh-keygen,ssh))

$(eval $(call package_file,usr/ssh/vendor/tinyssh/LICENSE.md,os/licenses/tinyssh-LICENSE,ssh))
$(eval $(call package_file,usr/ssh/vendor/tinyssh/cryptoint/LICENSE,os/licenses/cryptoint-LICENSE,ssh))
