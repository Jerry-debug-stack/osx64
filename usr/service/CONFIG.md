# Service configuration limits

The manager reads system units from `/root/os/etc/services/system`, the boot
selection from `/root/os/etc/services/boot.list`, and user units from
`/root/etc/services/user`. The local `manager.conf` is
`/root/etc/services/manager.conf`.

| Key | Default | Allowed values | Invalid value |
| --- | ---: | ---: | --- |
| `MaxUnits` in `manager.conf` | 256 units | 1–1024 units | Keep the default and log the error |
| `StartTimeoutMs` in a unit | 12000 ms | 1–1000000 ms | Reject that unit |
| `StopTimeoutMs` in a unit | 3000 ms | 1–60000 ms | Reject that unit |

`StartTimeoutMs` is the readiness deadline for `Type=notify`; a simple unit
becomes active when it starts. On readiness timeout, the manager sends SIGTERM
and begins the stop deadline. On stop timeout it sends SIGKILL. Reaching
`MaxUnits` leaves further units unloaded and records a load error. The
corresponding constants live in `service.h`.

Network call deadlines are unsigned milliseconds. `NET_TIMEOUT_INFINITE`
(`UINT32_MAX`) removes the caller deadline; TCP's SYN retry ceiling still
applies. Zero polls `udp_recvfrom` and `tcp_recv` immediately, but is invalid
for `net_ping`, `tcp_connect`, `tcp_accept`, and `tcp_send`. The independent
`tcp_set_failure_timeout` accepts zero to disable the data retransmission
deadline and values of at least 1000 ms otherwise; its default is 120000 ms.
The public definitions and per-call details live in `usr/include/unet.h` and
`usr/include/sysapi.h`.
