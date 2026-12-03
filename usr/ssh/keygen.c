/* Generate TinySSH's binary Ed25519 host-key pair on the target disk.
 * Never put a host private key in the image or PXE/TFTP tree. */
#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"
#include "vendor/tinyssh/crypto_sign_ed25519.h"
#include "vendor/tinyssh/purge.h"

#define SSH_DIR "/etc/ssh"
#define SSH_PUBLIC SSH_DIR "/ed25519.pk"
#define SSH_SECRET SSH_DIR "/.ed25519.sk"

static int write_exact(const char *path, const void *buffer, size_t count)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_SYNC, 0600);
    if (fd < 0)
        return -2; /* no new file: never remove an existing key */
    size_t done = 0;
    while (done < count) {
        ssize_t n = write(fd, (const char *)buffer + done, count - done);
        if (n <= 0)
            break;
        done += (size_t)n;
    }
    int closed = close(fd);
    return done == count && closed == 0 ? 0 : -1;
}

int main(char *argv[])
{
    /* osx64 passes only the argument vector, without program name or argc. */
    if (argv && argv[0]) {
        dprintf(2, "usage: ssh-keygen\n");
        return 2;
    }
    mkdir("/etc", 0755);
    mkdir(SSH_DIR, 0700);

    /* Do not overwrite or silently repair an existing host identity. */
    int fd = open(SSH_PUBLIC, O_RDONLY | O_NOFOLLOW, 0);
    if (fd >= 0) {
        close(fd);
        dprintf(2, "ssh-keygen: host key already exists\n");
        return 1;
    }
    fd = open(SSH_SECRET, O_RDONLY | O_NOFOLLOW, 0);
    if (fd >= 0) {
        close(fd);
        dprintf(2, "ssh-keygen: host key already exists\n");
        return 1;
    }

    unsigned char public_key[crypto_sign_ed25519_PUBLICKEYBYTES];
    unsigned char secret_key[crypto_sign_ed25519_SECRETKEYBYTES];
    int result = 1;
    if (crypto_sign_ed25519_keypair(public_key, secret_key) != 0)
        goto done;
    int written = write_exact(SSH_SECRET, secret_key, sizeof secret_key);
    if (written != 0) {
        if (written == -1)
            unlink(SSH_SECRET);
        goto done;
    }
    written = write_exact(SSH_PUBLIC, public_key, sizeof public_key);
    if (written != 0) {
        if (written == -1)
            unlink(SSH_PUBLIC);
        unlink(SSH_SECRET);
        goto done;
    }
    if (sync() != 0) {
        dprintf(2, "ssh-keygen: sync failed; verify persistence before use\n");
        goto done;
    }
    printf("ssh-keygen: generated persistent Ed25519 host key\n");
    result = 0;

done:
    purge(secret_key, sizeof secret_key);
    purge(public_key, sizeof public_key);
    if (result && fd < 0)
        dprintf(2, "ssh-keygen: unable to create host key\n");
    return result;
}
