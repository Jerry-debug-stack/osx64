#ifndef OS_USER_ERROR_H
#define OS_USER_ERROR_H

/* User-visible integer failures. Success remains syscall-specific: zero,
 * a byte count, a descriptor, or a PID. -1 marks a path that has not yet
 * preserved its failure cause; do not use it for newly classified errors.
 * These are OS ABI values, not POSIX errno numbers. */
enum os_error {
    OS_ERR_UNCLASSIFIED  = -1,
    OS_ERR_INVALID       = -100,
    OS_ERR_BAD_ADDRESS   = -101,
    OS_ERR_NO_MEMORY     = -102,
    OS_ERR_NOT_FOUND     = -103,
    OS_ERR_EXISTS        = -104,
    OS_ERR_BAD_FD        = -105,
    OS_ERR_NOT_DIR       = -106,
    OS_ERR_IS_DIR        = -107,
    OS_ERR_BUSY          = -108,
    OS_ERR_READ_ONLY     = -109,
    OS_ERR_IO            = -110,
    OS_ERR_NO_SPACE      = -111,
    OS_ERR_TIMEOUT       = -112,
    OS_ERR_INTERRUPTED   = -113,
    OS_ERR_AGAIN         = -114,
    OS_ERR_UNAVAILABLE   = -115,
    OS_ERR_BAD_FORMAT    = -116,
    OS_ERR_TRUNCATED     = -117,
    OS_ERR_NET_UNREACH   = -118,
    OS_ERR_CONN_RESET    = -119,
    OS_ERR_ICMP          = -120,
    OS_ERR_TOO_LARGE     = -121,
    OS_ERR_ADDR_IN_USE   = -122,
    OS_ERR_NO_CHILD      = -123,
    OS_ERR_UNSUPPORTED   = -124,
    OS_ERR_DNS_NXDOMAIN  = -125,
    OS_ERR_DNS_RESPONSE  = -126,
    OS_ERR_TOO_MANY_FILES = -127,
    OS_ERR_NOT_EMPTY     = -128,
    OS_ERR_CROSS_DEVICE  = -129,
    OS_ERR_BROKEN_PIPE   = -130,
    OS_ERR_NO_REPLY      = -131,
    OS_ERR_SERVICE_FAILED = -132,
    OS_ERR_DNS_NO_ANSWER = -133,
    OS_ERR_DNS_NO_SERVER = -134,
    /* The remote application replied with a valid protocol-level rejection.
     * Its HTTP status or TFTP ERROR code is reported separately by the tool. */
    OS_ERR_REMOTE_REJECTED = -135,
    OS_ERR_TOO_MANY_LINKS = -136,
    OS_ERR_NOT_PERMITTED = -137,
    OS_ERR_ACCESS = -139,
    OS_ERR_NO_DEVICE = -140,
    OS_ERR_SPIPE = -141,
    OS_ERR_NO_PROCESS = -142,
    OS_ERR_SYMLINK_LOOP = -138,
    OS_ERR_IN_PROGRESS = -143,
    OS_ERR_ALREADY = -144,
    OS_ERR_AF_UNSUPPORTED = -145,
    OS_ERR_INVALID_ENCODING = -146,
    OS_ERR_NAME_TOO_LONG = -147,
};

#endif
