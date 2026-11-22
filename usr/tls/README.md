# TLS client port

`vendor/mbedtls` contains the unmodified Mbed TLS 3.6.7 `include`, `library`,
`3rdparty`, and `LICENSE` directories. The release archive was checked against
SHA-256 `a7e8bcbec0e6f761b4af24f25677626b35f762f68eef79c08677a363212d11f6`.
The upstream license is Apache-2.0 OR GPL-2.0-or-later.

`tls_config.h` removes host networking, filesystem, timing, and persistent-key
storage hooks. `port.c` supplies monotonic time, UTC conversion, secure memory
clearing, and randomness from the kernel `getrandom` interface. The client
requires certificate-chain and hostname validation before sending HTTP data.

`ca.pem` is a snapshot of the development host's
`/etc/ssl/certs/ca-certificates.crt`. The `net` package installs it as
`os/etc/ssl/certs/ca.pem`; `httpsget` reads it from the active `OS_ROOT`.
Update that snapshot deliberately when trust anchors change. The OS does not
automatically inherit the host's later trust-store changes.
