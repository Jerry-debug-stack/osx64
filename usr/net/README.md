# IPv4 interface configuration

The network stack currently supports IPv4 only. `AF_INET6` is reserved in
the socket headers, but `socket(AF_INET6, ...)` returns `EAFNOSUPPORT`;
IPv6 address parsing and network configuration are unavailable.

`netmanager` is the only normal writer of kernel interface configurations.
It starts one DHCP child per interface whose policy is `Mode=dhcp`. The
packaged `os/etc/network/default.conf` applies to every interface. A file
named `/root/etc/network/interfaces/<mac>.conf` overrides it for that NIC;
write the MAC in lower case with hyphens, such as
`52-54-00-11-11-01.conf`. The directory is created at boot and survives OS
package updates. On a one-NIC installation, the old
`/root/etc/network/ethernet.conf` is read if no MAC file exists.

Example static interface:

```ini
Mode=static
Address=192.0.2.10/24
Address=192.0.2.11/24
Gateway=192.0.2.1
Metric=100
DNS=192.0.2.53
Route=198.51.100.0/24,192.0.2.1,20
```

`Mode=dhcp` may also carry static `Address` and `Route` lines. A zero route
gateway means on-link. `Mode=off` removes the interface's addresses and
routes. `Mode=boot` retains the GRUB `net.ip`, `net.mask`, and `net.gateway`
settings on eth0; it is invalid for later interfaces. Routes are selected by
longest prefix, then lower metric, then stable interface index. A down link
is skipped. The resolver in `/run/network/resolver` follows the available
default route with the lowest metric.

`netctl show` lists the current addresses and routes; `netctl route get IP`
shows the chosen path. `netctl addr add/del`, `route add/del`, and
`dhcp ethN on/off` send acknowledged requests through `/run/network`.
These changes last until reboot. Edit the MAC file for persistent changes
and run `svc restart system:netmanager` to apply them. Old `netctl static` and `clear`
forms are available only when exactly one NIC exists.

The syscall ABI also exposes `net_if_get`, `net_if_replace`,
`net_route_query`, `udp_open_bound`, `tcp_connect_bound`, and
`tcp_listen_bound`. Interface indices start at one; `eth0` is index one.
Persistent policy must use the MAC because PCI discovery order may change.
