# 8570p host development environment

This directory owns the host side of the physical 8570p setup: PXE DHCP/TFTP,
serial console, the Mihomo target route, and the explicit PXE release catalog.
Kernel and user programs remain in the normal checkout.

## Current machine state

```text
Target SSH:          192.168.77.103 (reachable)
PXE host address:    192.168.77.1/24 on enp0s13f0u1u4
Target MAC:          a0:d3:c1:6f:64:58
Host USB NIC:        6c:1f:f7:d1:b1:fb (ASIX AX88179)
Serial bridge:       067b:23a3 ATEN/Prolific, sysfs ttyUSB0 = 188:0
Active PXE release:  netpoll-1
TFTP root:           /var/lib/tftp/osx64
Root UUID:           64034b95-dae9-4691-b1d0-59aed7d4f10a
Controller requests: /run/osx64-8570p/requests
```

The serial nodes are optional. Use SSH when `/dev/ttyUSB0` or
`/dev/osx64-serial` is absent; `devnet bootstrap` installs a udev rule and an
`mknod` fallback.

## Target disk and directory layout

The 8570p's internal AHCI disk is `/dev/sda` (512-byte logical sectors, MBR):

| Partition | Start sector | Sector count | Size | Filesystem UUID | Role |
| --- | ---: | ---: | ---: | --- | --- |
| `/dev/sda1` | 2048 | 2097152 | 1 GiB | `360eb265-62f8-45e2-8405-563417cdb021` | BOOT, mounted at `/boot` |
| `/dev/sda2` | 2099200 | 16777216 | 8 GiB | `64034b95-dae9-4691-b1d0-59aed7d4f10a` | SYSTEM, mounted at `/persist` |
| `/dev/sda3` | 18876416 | 33554432 | 16 GiB | `cb30653f-b91e-442b-8483-1302467732d7` | Not mounted by the current layout |

`root=UUID=...` selects SYSTEM. The kernel finds BOOT on the same disk by its
bootable MBR flag and `/osx64-boot.marker` at the partition root. The BOOT
filesystem contains `/boot.cfg`, `/grub/`, and `/kernels/<release>/kernel.elf`;
`boot.cfg` contains `set os_release=<release>`. The installed release selected
on this machine is `v00000002`.

| Runtime path | Backing path or purpose |
| --- | --- |
| `/` | RAMFS |
| `/run/os` | Selected disk release under `/persist/os/<release>`; a RAM user bundle when `user=module` |
| `/bin`, `/usr/bin` | `/run/os/bin` |
| `/etc`, `/var`, `/root` | `/persist/etc`, `/persist/var`, `/persist/home/root` |
| `/opt`, `/usr/local` | `/persist/opt`, `/persist/local` |
| `/usr/include` | `/opt/osx64-sdk/current/sysroot/usr/include` |

The separately installed native toolchain is under `/opt/osx64-sdk/v1`.
`/opt/osx64-sdk/current` points to `v1`, and command links such as `gcc`,
`make`, `nasm`, `as`, and `ld` live in `/usr/local/bin`. It is outside the
versioned OS user bundle. The native GRUB image kit has no installed directory;
`/boot/grub` contains the files used for booting.

## One systemd unit

The controller reads the root-owned `/etc/osx64-8570p/dnsmasq.conf` copy.
Run `devnet bootstrap` after changing the versioned controller, network or
dnsmasq configuration.
The host uses one controller unit:

```text
osx64-8570p.service
```

It runs:

```text
/usr/local/libexec/osx64-8570p/control.sh run
```

The controller owns:

```text
dnsmasq DHCP/TFTP
Mihomo policy route / nftables rules
/run/osx64-8570p/requests
```

`devnet publish` and `devnet use` drop an explicit request file into that
directory.  The controller picks it up, runs the operation as the checkout
owner and writes a separate reply under `/run/osx64-8570p/results/` for each
request. They do not create extra
systemd units, do not need a new approval, and do not write `/var/lib` from
the agent workspace.

The previous split layout (`osx64-8570p-pxe.service`,
`osx64-8570p-router.service`, `osx64-pxe-publish@.service`) is history only.
The next `devnet bootstrap` removes those live units and installs the
controller.

## One-time privileged setup

Connect the USB Ethernet adapter and serial bridge, then from the desktop:

```sh
cd /home/jerry/Develop/osdev/osx64
./host/8570p/devnet bootstrap
```

One authorization installs:

- current-kernel `ax_usb_nic` and `/usr/local/libexec/osx64-8570p/`;
- the single `osx64-8570p.service` controller;
- serial udev rule and `/dev/ttyUSB0` fallback;
- the scoped polkit rule for controlling the controller.

It enables and starts the controller.  It does **not** install a timer and it
does **not** publish automatically.  After this migration the controller is
run from root-owned copies in `/usr/local/libexec/osx64-8570p/`; changes to
controller scripts, unit or polkit rules require another bootstrap.

## Explicit PXE releases

Publishing is always an explicit version selection.  There is no background
process that replaces the active kernel or user bundle.

`pxe/8570p.env` currently selects `PXE_USER_MODE=module`: each published
release includes the full RAM user tar. `PXE_USER_MODE=disk` publishes only
the kernel and a GRUB menu that uses the already installed disk user release;
it does not install or update user programs. The release records its mode, so
`devnet use` can reactivate either kind. Use disk mode only when the installed
user release matches the PXE kernel ABI. Older releases without a mode marker
are treated as module releases.

```sh
./host/8570p/devnet publish                 # current tree, generated id
./host/8570p/devnet publish my-release      # choose an id
./host/8570p/devnet list                    # list active + stored
./host/8570p/devnet use my-release          # activate an older release
./host/8570p/devnet delete old-release      # delete an inactive release
./host/8570p/devnet cleanup                 # reset stale split units
```

`delete` refuses the currently active release; switch with `use` first and
then remove the old one.  The `list` output marks the active release with
`*`.

`publish` sends a request to the controller.  The root controller runs
`publish-pxe.sh` as the checkout owner, builds the current tree, stores the
complete payload in:

```text
/var/lib/tftp/osx64/releases/<release>/
```

then atomically switches:

```text
kernel.elf
user-update.tar
boot/grub/grub.cfg
CURRENT
```

Older releases are retained until explicitly deleted.  `use` only copies the
selected stored payload back to the TFTP root; it does not rebuild anything.
`delete` removes one inactive release directory; it refuses the active release.

`stage` only builds into the local staging directory and does not activate:

```sh
./host/8570p/devnet stage
```

## Service commands

```sh
./host/8570p/devnet pxe       # start the controller (PXE + router)
./host/8570p/devnet up        # same
./host/8570p/devnet down      # stop controller, PXE and router
./host/8570p/devnet status    # unit state + CURRENT release
```

The controller is enabled at boot.  It needs NetworkManager and the Mihomo TUN
for the router part; if Mihomo is absent, PXE still runs and the router failure
is logged.

Logs:

```sh
journalctl -u osx64-8570p.service -b
cat /run/osx64-8570p/operation.log
```

## Network and routing

The PXE interface is `enp0s13f0u1u4`.  dnsmasq binds only that interface and
serves:

```text
DHCP range:   192.168.77.100-120
Fixed target: 192.168.77.103
Gateway/DNS:  192.168.77.1
TFTP root:    /var/lib/tftp/osx64
GRUB core:    boot/grub/i386-pc/core.0 (legacy)
              boot/grub/x86_64-efi/core.efi (x86_64 EFI)
```

`network.sh` adds this policy route for the target:

```text
ip rule add from 192.168.77.103 lookup 2022 priority 1000
```

Mihomo owns table `2022`.  `router.nft` adds target-only forwarding/NAT.
Stopping the controller removes the policy rule, nftables table and iptables
rules; DHCP/TFTP stop with it.

## Serial and SSH

Preferred control path while `/dev/ttyUSB0` is missing:

```sh
ssh root@192.168.77.103
```

The shell does not accept a remote command request in this build; use an
interactive PTY.  The current kernel exposes `/sys/build` and
`/sys/file_cache`; use them to verify the actually booted release.  A non-login test can be driven with:

```sh
ssh -F /dev/null -tt -o StrictHostKeyChecking=no \
    -o UserKnownHostsFile=/dev/null root@192.168.77.103
```

Once bootstrap has created the node:

```text
/dev/ttyUSB0
/dev/osx64-serial
```

mode `0666`, 115200 8N1.

## Target PXE boot

The DHCP configuration advertises both legacy `i386-pc/core.0` and
`x86_64-efi/core.efi`.  GRUB loads the active `grub.cfg`, then `kernel.elf`
and `user-update.tar`.  Use the firmware boot-menu/order to select PXE; the
host cannot change the laptop firmware boot order.

The generated PXE menu defaults to the PXE kernel and RAM user bundle. Its
second entry uses the PXE kernel with installed disk userspace. The selected
SYSTEM partition must match `PXE_ROOT_UUID` in `pxe/8570p.env`.

The current PXE user bundle is 75,489,280 bytes. The kernel limit is 96 MiB
(`USER_BUNDLE_MAX_BYTES`); do not reduce it back to 16 MiB or the bundle is
rejected as invalid.

## Systemd snapshot

An exact installed-unit snapshot is under `systemd/`:

```text
systemd/osx64-8570p.service
systemd/history/osx64-8570p-pxe.service
systemd/history/osx64-8570p-router.service
systemd/history/osx64-pxe-publish@.service
systemd/dnsmasq.conf.installed
systemd/49-osx64-8570p.rules.installed
systemd/SHA256SUMS
systemd/STATE.txt
```

See `systemd/README.md`.  The single controller source is
`host/8570p/osx64-8570p.service`; the installed split units are retained in
`history/` for audit.  The live files remain under `/etc/systemd/system`.

## Recent terminal fixes

```text
clear:      ESC[H ESC[2J ESC[3J (visible screen + scrollback)
readline:   left/right/home/end move the cursor directly; insert/delete/
            Ctrl+K/Ctrl+U/Ctrl+D edit in place with ICH/DCH; history replaces
            the line in place.  Boundary backspace/delete are no-ops.  After
            the initial prompt there is no full redraw path.  The local VGA
            console now draws a hardware underline cursor; SSH/COM1 terminals
            keep their emulator cursor.
```

The screen emulator also implements `ESC 7/8` and `CSI s/u`.

## Recovery

If the controller route is broken, the manual fallback is still available:

```sh
pkexec bash host/8570p/manual-pxe.sh
```

It serves the local staging directory directly and bypasses the version catalog.
`manual-pxe.sh` is only a rescue path.

## Host requirements

`dnsmasq`, `grub-mknetdir`, `NetworkManager`, `nftables`, `iptables`, `polkit`,
`pkexec`, `runuser`, `modinfo`, and an ASIX module built for the running
kernel.  The module is kept at
`../osx64-docs/net/driver/ax_usb_nic-$(uname -r).ko`; a kernel upgrade requires
rebuilding it and rerunning `devnet bootstrap`.
