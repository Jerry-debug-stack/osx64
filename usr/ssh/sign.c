/* The osx64 server has one trusted process address space per connection.
 * Read the persistent binary Ed25519 secret only for signing, then erase it. */
#include "sysapi.h"
#include "uconst.h"
#include "ustring.h"
#include "vendor/tinyssh/sshcrypto.h"
#include "vendor/tinyssh/subprocess.h"
#include "vendor/tinyssh/purge.h"

#define SSH_KEY_DIR "/root/etc/ssh"

int subprocess_sign(unsigned char *signature, long long signature_length,
                    const char *keydir, unsigned char *hash, long long hash_length)
{
    unsigned char secret[sshcrypto_sign_SECRETKEYMAX];
    unsigned char signed_hash[sshcrypto_sign_MAX + sshcrypto_hash_MAX];
    unsigned long long signed_length = 0;
    char path[128];
    int result = -1;
    int fd = -1;

    if (!signature || !hash || !keydir || strcmp(keydir, SSH_KEY_DIR) != 0 ||
        !sshcrypto_sign || !sshcrypto_sign_secretkeyfilename ||
        signature_length != sshcrypto_sign_bytes ||
        hash_length != sshcrypto_hash_bytes ||
        sshcrypto_sign_secretkeybytes < 0 ||
        (size_t)sshcrypto_sign_secretkeybytes > sizeof secret ||
        hash_length > sshcrypto_hash_MAX)
        goto done;

    size_t prefix = strlen(SSH_KEY_DIR);
    size_t name = strlen(sshcrypto_sign_secretkeyfilename);
    if (prefix + 1 + name + 1 > sizeof path) goto done;
    memcpy(path, SSH_KEY_DIR, prefix);
    path[prefix] = '/';
    memcpy(path + prefix + 1, sshcrypto_sign_secretkeyfilename, name + 1);
    fd = open(path, O_RDONLY | O_NOFOLLOW, 0);
    if (fd < 0) goto done;
    stat_t st;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.mode) ||
        st.file_size != (uint64_t)sshcrypto_sign_secretkeybytes)
        goto done;
    size_t got = 0;
    while (got < (size_t)sshcrypto_sign_secretkeybytes) {
        ssize_t n = read(fd, (char *)secret + got,
                         (size_t)sshcrypto_sign_secretkeybytes - got);
        if (n <= 0) goto done;
        got += (size_t)n;
    }
    if (sshcrypto_sign(signed_hash, &signed_length, hash,
                       (unsigned long long)hash_length, secret) != 0 ||
        signed_length != (unsigned long long)(signature_length + hash_length))
        goto done;
    memcpy(signature, signed_hash, (size_t)signature_length);
    result = 0;

done:
    if (fd >= 0) close(fd);
    purge(secret, sizeof secret);
    purge(signed_hash, sizeof signed_hash);
    purge(path, sizeof path);
    return result;
}
