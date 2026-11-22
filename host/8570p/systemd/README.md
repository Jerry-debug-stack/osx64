# Installed systemd snapshot

## Current design: one controller

The live design has one unit:

```text
osx64-8570p.service
```

It runs `/home/jerry/Develop/osdev/osx64/host/8570p/control.sh run`.  The unit reads the controller from the checkout, so controller changes only need `systemctl restart osx64-8570p.service`; only unit/polkit changes need another bootstrap.  The controller owns
dnsmasq, the Mihomo policy route, and a small `osx64/.pxe-control/requests`
directory.  `devnet publish`, `use` and `delete` drop explicit request files
there; they do not install or start extra systemd units.

The unit source is:

```text
host/8570p/osx64-8570p.service
```

## Historical snapshot

The previous split layout was captured at 2026-11-22 05:29 PST:

```text
history/osx64-8570p-pxe.service
history/osx64-8570p-router.service
history/osx64-8570p-publish@.service
```

Those files are retained for audit only.  `devnet bootstrap` removes the
corresponding live units and installs the single controller.

## Installed configuration snapshot

```text
dnsmasq.conf.installed          /etc/osx64-8570p/dnsmasq.conf
49-osx64-8570p.rules.installed  scoped polkit rule (old split-unit version)
```

The editable sources are one directory up.  The polkit rule is regenerated
by `install.sh` for the single `osx64-8570p.service`.

The live files remain under `/etc/systemd/system`; this directory is for
audit and recovery.  To restore manually, copy a unit to
`/etc/systemd/system/` and run `systemctl daemon-reload`.
