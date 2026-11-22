#!/usr/bin/env bash
set -euo pipefail

(( EUID == 0 )) || { echo 'This helper is for the root-owned system units.' >&2; exit 1; }
base=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
lan=enp0s13f0u1u4
wan=Mihomo
client=192.168.77.103
profile=osx64-8570p-lab
table=osx64_8570p_router
route_table=2022
route_priority=1000
outbound=( -i "$lan" -o "$wan" -s "$client" -j ACCEPT )
returning=( -i "$wan" -o "$lan" -d "$client"
            -m conntrack --ctstate ESTABLISHED,RELATED -j ACCEPT )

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

router_check() {
    [[ -d /sys/class/net/$wan ]] || {
        echo 'Mihomo TUN is absent; start Clash/Mihomo first.' >&2
        return 1
    }
    ip -4 -o addr show dev "$lan" | grep -Fq '192.168.77.1/24'
    ip -4 route get 1.1.1.1 from "$client" iif "$lan" |
        grep -Fq "dev $wan "
    [[ -n $(dig @192.168.77.1 example.com A +time=2 +tries=1 +short) ]] || {
        echo 'Mihomo DNS is not answering on 192.168.77.1:53.' >&2
        return 1
    }
    nft -c -f "$base/router.nft"
}

route_off() {
    ip rule del from "$client" lookup "$route_table" priority "$route_priority" \
        2>/dev/null || true
}

router_off() {
    route_off
    if iptables -C FORWARD "${returning[@]}" 2>/dev/null; then
        iptables -D FORWARD "${returning[@]}"
    fi
    if iptables -C FORWARD "${outbound[@]}" 2>/dev/null; then
        iptables -D FORWARD "${outbound[@]}"
    fi
    if nft list table ip "$table" >/dev/null 2>&1; then
        nft delete table ip "$table"
    fi
}

router_on() {
    if nft list table ip "$table" >/dev/null 2>&1; then
        echo "Existing $table table is not owned by this service; stop the old router first." >&2
        return 1
    fi
    # Mihomo exposes its routes in table 2022, but its default rules do not
    # select that table for the lab source address.
    ip rule del from "$client" lookup "$route_table" priority "$route_priority" \
        2>/dev/null || true
    ip rule add from "$client" lookup "$route_table" priority "$route_priority"
    if ! router_check; then
        route_off
        return 1
    fi
    if [[ $(< /proc/sys/net/ipv4/ip_forward) != 1 ]]; then
        sysctl -q -w net.ipv4.ip_forward=1
    fi
    nft -f "$base/router.nft"
    if ! iptables -C FORWARD "${outbound[@]}" 2>/dev/null; then
        if ! iptables -I FORWARD 1 "${outbound[@]}"; then
            router_off
            return 1
        fi
    fi
    if ! iptables -C FORWARD "${returning[@]}" 2>/dev/null; then
        if ! iptables -I FORWARD 2 "${returning[@]}"; then
            router_off
            return 1
        fi
    fi
}

case ${1:-} in
    prepare) prepare ;;
    router-check) router_check ;;
    router-on) router_on ;;
    router-off) router_off ;;
    *) echo "usage: $0 prepare|router-check|router-on|router-off" >&2; exit 2 ;;
esac
