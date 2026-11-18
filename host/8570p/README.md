# 8570p development network on the host

This directory owns the **host-side** development setup. The OS kernel and
user programs remain under the normal build tree. PXE artifacts are staged at
`/var/lib/tftp/osx64`; configuration and units installed into `/etc` and
`/usr/local/libexec` are root-owned copies of the files here.

## One-time installation

Run `./host/8570p/devnet install` from the host desktop. It asks for one
administrator authorization and installs two system units:

- `osx64-8570p-pxe.service`: prepares the dedicated ASIX link and supervises
  dnsmasq in the foreground for DHCP/TFTP. It binds only `enp0s13f0u1u4`.
- `osx64-8570p-router.service`: adds the target-only forwarding/NAT rules via
  the existing `Mihomo` TUN. PXE can run without this unit.

The installer does **not** start either unit or enable them at boot. It copies
the current-kernel `ax_usb_nic` module from
`../notes/net/driver/ax_usb_nic-$(uname -r).ko` unless a module path is passed
to `devnet install`. A host kernel upgrade requires a matching rebuilt module
and another install.

The installed polkit rule permits the checkout owner to start, stop, and
restart **only** these two root-owned units without another password prompt.
The units run copied, root-owned scripts and configuration; editing the
checkout cannot silently change what runs as root. Unit-file changes require
another one-time install. No general `sudo` access is granted.

## Daily commands

```sh
./host/8570p/devnet stage   # build and update TFTP files; no root
./host/8570p/devnet pxe     # stage, then start DHCP/TFTP only
./host/8570p/devnet up      # stage, then start DHCP/TFTP and router
./host/8570p/devnet status
./host/8570p/devnet down
```

The service can also be controlled directly:

```sh
systemctl status osx64-8570p-pxe.service osx64-8570p-router.service
systemctl start osx64-8570p-pxe.service
systemctl start osx64-8570p-router.service
journalctl -u osx64-8570p-pxe.service -u osx64-8570p-router.service -b
```

`stage` updates the next PXE boot. It does not reboot the 8570p. The PXE
source settings, including the root UUID, remain in `pxe/8570p.env`.
`dnsmasq.conf` advertises `192.168.77.1` as the target's DNS and gateway;
Mihomo supplies DNS on that host address. The router unit needs Mihomo's TUN
to exist when it starts. Stopping the router leaves DHCP/TFTP available.

## Transition from the old helper

The existing manually started dnsmasq uses the same DHCP port. The new PXE
unit will refuse to take it over while that process is running. After
installation, run `./host/8570p/devnet adopt` once. It checks the old PID and
exact command, stops only the known PXE-only daemon, then starts the systemd
unit. If the new unit fails, it attempts to restore the old daemon. It asks
for administrator authorization because it stops the old root process. A
brief development-network interruption is expected. Then use
`./host/8570p/devnet up` for the router. If the old router configuration is
running, `adopt` refuses to stop it; shut it down with the old helper first.
The old `notes/net/8570p-env.sh` and `notes/net/8570p-router.sh` remain only
for this transition.

The development host needs `dnsmasq`, `grub-mknetdir`, `NetworkManager`,
`nftables`, `iptables`, `polkit`, `pkexec`, `modinfo`, and the matching ASIX
module. These programs are already present on the current host.
