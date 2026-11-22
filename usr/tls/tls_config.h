#ifndef OSX64_MBEDTLS_CONFIG_H
#define OSX64_MBEDTLS_CONFIG_H

/* Keep the vendor configuration intact and replace its host OS hooks. */
#include "mbedtls/mbedtls_config.h"

#undef MBEDTLS_NET_C
#undef MBEDTLS_TIMING_C
#undef MBEDTLS_FS_IO
#undef MBEDTLS_PSA_ITS_FILE_C
#undef MBEDTLS_PSA_CRYPTO_STORAGE_C
#undef MBEDTLS_DEBUG_C
#define MBEDTLS_NO_PLATFORM_ENTROPY
#define MBEDTLS_PSA_CRYPTO_EXTERNAL_RNG
#define MBEDTLS_PLATFORM_GMTIME_R_ALT
#define MBEDTLS_PLATFORM_MS_TIME_ALT
#define MBEDTLS_PLATFORM_ZEROIZE_ALT
/* Use Mbed TLS's built-in IP literal parser instead of host inet_pton. */
#define MBEDTLS_TEST_SW_INET_PTON

#endif
