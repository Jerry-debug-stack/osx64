#!/usr/bin/env bash
# Manual PXE server for the 8570p when the installed system units or the
# predictable interface name no longer match the current host.
#
# Run from the desktop with:
#   pkexec bash host/8570p/manual-pxe.sh
# Optional: manual-pxe.sh /path/to/tftp-root enp0s13f0u1u4c2
set -euo pipefail

(( EUID == 0 )) || {
    echo 'This script needs root for DHCP/TFTP and the 192.168.77.1 address.' >&2
    exit 1
}

tftp=${1:-$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)/target/pxe-stage}
iface=${2:-}
target_mac=${PXE_TARGET_MAC:-a0:d3:c1:6f:64:58}

if [[ ! -f $tftp/boot/grub/i386-pc/core.0 ||
      ! -f $tftp/kernel.elf || ! -f $tftp/user-update.tar ]]; then
    echo "Missing PXE artifacts under $tftp; run 'make pxe-stage PXE_DIR=$tftp' first." >&2
    exit 1
fi

# dnsmasq drops privileges before reading TFTP.  A checkout under /home is
# normally mode 0700, so publish a root-owned snapshot to the system TFTP
# path instead of weakening the home directory permissions.
if [[ $tftp == /home/* ]]; then
    system_tftp=/var/lib/tftp/osx64
    staged=${system_tftp}.new
    rm -rf -- "$staged"
    mkdir -p -- "$staged"
    cp -a -- "$tftp/." "$staged/"
    chmod -R a+rX -- "$staged"
    rm -rf -- "$system_tftp"
    mv -- "$staged" "$system_tftp"
    tftp=$system_tftp
    echo "Published PXE snapshot to $tftp"
fi
if pgrep -x dnsmasq >/dev/null; then
    echo 'A dnsmasq process is already running; stop it or use the system unit.' >&2
    exit 1
fi

if [[ -z $iface ]]; then
    for candidate in /sys/class/net/*; do
        [[ -r $candidate/address ]] || continue
        if [[ $(<"$candidate/address") == 6c:1f:f7:d1:b1:fb ]]; then
            iface=$(basename "$candidate")
            break
        fi
    done
fi
[[ -n $iface && -d /sys/class/net/$iface ]] || {
    echo 'Could not find the ASIX host interface by MAC 6c:1f:f7:d1:b1:fb.' >&2
    exit 1
}

if ! ip -4 -o addr show dev "$iface" | grep -Fq '192.168.77.1/24'; then
    ip link set dev "$iface" up
    ip addr replace 192.168.77.1/24 dev "$iface"
fi
if [[ $(cat /sys/class/net/$iface/carrier 2>/dev/null || echo 0) != 1 ]]; then
    echo "Warning: $iface has no carrier; connect the target Ethernet cable." >&2
fi

conf=$(mktemp /tmp/osx64-manual-pxe.XXXXXX)
cleanup() {
    rm -f -- "$conf"
    ip addr del 192.168.77.1/24 dev "$iface" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

cat > "$conf" <<DNSMASQ
port=0
interface=$iface
bind-interfaces
dhcp-range=192.168.77.100,192.168.77.120,255.255.255.0,12h
dhcp-host=$target_mac,id:*,192.168.77.103
dhcp-option=option:router,192.168.77.1
dhcp-option=option:dns-server,192.168.77.1
dhcp-boot=boot/grub/i386-pc/core.0
enable-tftp
tftp-root=$tftp
log-dhcp
DNSMASQ

dnsmasq --test --conf-file="$conf"
echo "PXE DHCP/TFTP on $iface, serving $tftp"
echo 'Leave this process running while the target boots; Ctrl-C stops it.'
dnsmasq --keep-in-foreground --log-facility=- --conf-file="$conf"
