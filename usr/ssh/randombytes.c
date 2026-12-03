/* osx64 adapter for TinySSH's void randombytes interface.  Failure must
 * terminate the process: returning would let key exchange use weak bytes. */
#include "sysapi.h"
#include "vendor/tinyssh/randombytes.h"

void randombytes(void *destination, long long length)
{
    unsigned char *out = destination;
    if (length < 0 || (length && !out))
        exit(111);
    while (length) {
        size_t chunk = length > 256 ? 256 : (size_t)length;
        int got = getrandom(out, chunk);
        if (got != (int)chunk)
            exit(111);
        out += chunk;
        length -= chunk;
    }
    __asm__ __volatile__("" : : "r"(destination) : "memory");
}

const char *randombytes_source(void)
{
    return "osx64-getrandom-rdrand";
}
