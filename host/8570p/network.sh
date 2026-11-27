#!/usr/bin/env bash
# Basic dedicated cable setup when no host-specific forwarding script is installed.
set -euo pipefail

(( EUID == 0 )) || { echo 'This helper is for the root-owned system unit.' >&2; exit 1; }
base=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
lan=enp0s13f0u1u4
profile=osx64-8570p-lab

prepare() {
    "$base/link.sh" ensure
    if ip -4 -o addr show dev "$lan" | grep -Fq '192.168.77.1/24'; then
        return 0
    fi
    if ! nmcli -t -f NAME connection show | grep -Fxq "$profile"; then
        nmcli connection add type ethernet ifname "$lan" \
            802-3-ethernet.mac-address 6C:1F:F7:D1:B1:FB \
            connection.id "$profile" ipv4.method manual \
            ipv4.addresses 192.168.77.1/24 ipv4.never-default yes \
            ipv6.method disabled
    fi
    nmcli connection up "$profile" ifname "$lan"
    ip -4 -o addr show dev "$lan" | grep -Fq '192.168.77.1/24'
}

case ${1:-} in
    prepare) prepare ;;
    router-check) echo 'No host forwarding configuration installed.' >&2; exit 1 ;;
    router-on) echo 'No host forwarding configuration installed; PXE only.' ;;
    router-off) : ;;
    *) echo "usage: $0 prepare|router-check|router-on|router-off" >&2; exit 2 ;;
esac
