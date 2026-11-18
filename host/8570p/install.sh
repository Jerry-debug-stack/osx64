#!/usr/bin/env bash
set -euo pipefail

(( EUID == 0 )) || { echo 'Run once as root: sudo bash host/8570p/install.sh jerry' >&2; exit 1; }
(( $# >= 1 && $# <= 2 )) || { echo "usage: $0 USER [ASIX_MODULE]" >&2; exit 2; }
operator=$1
[[ $operator =~ ^[a-z_][a-z0-9_-]*$ ]] && getent passwd "$operator" >/dev/null || {
    echo 'Invalid local operator account.' >&2
    exit 2
}
base=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd -- "$base/../.." && pwd)
[[ $(stat -c %U "$repo") == "$operator" ]] || {
    echo 'The operator must own the osx64 checkout used for PXE staging.' >&2
    exit 2
}
module=${2:-$repo/../notes/net/driver/ax_usb_nic-$(uname -r).ko}
[[ -f $module ]] || { echo "Missing ASIX module: $module" >&2; exit 1; }
[[ $(modinfo -F name "$module") == ax_usb_nic ]] || {
    echo 'The supplied module is not ax_usb_nic.' >&2
    exit 1
}
[[ $(modinfo -F vermagic "$module" | cut -d' ' -f1) == "$(uname -r)" ]] || {
    echo 'The ASIX module does not match the running host kernel.' >&2
    exit 1
}
bash -n "$base/link.sh" "$base/network.sh" "$base/adopt.sh" "$base/devnet"
dnsmasq --test --conf-file="$base/dnsmasq.conf"

libexec=/usr/local/libexec/osx64-8570p
config=/etc/osx64-8570p
install -d -o root -g root -m 0755 "$libexec" "$libexec/driver" "$config" \
    /etc/polkit-1/rules.d
install -o root -g root -m 0755 "$base/link.sh" "$base/network.sh" \
    "$base/adopt.sh" "$libexec/"
install -o root -g root -m 0644 "$base/router.nft" "$libexec/router.nft"
install -o root -g root -m 0644 "$module" "$libexec/driver/ax_usb_nic-$(uname -r).ko"
install -o root -g root -m 0644 "$base/dnsmasq.conf" "$config/dnsmasq.conf"
install -o root -g root -m 0644 "$base/osx64-8570p-pxe.service" \
    "$base/osx64-8570p-router.service" /etc/systemd/system/

# The operator may manage exactly these two root-owned units. None of their
# executable scripts or configuration files are read from the writable repo.
rule=$(mktemp)
trap 'rm -f -- "$rule"' EXIT
sed "s/@OPERATOR@/$operator/g" "$base/operator.rules.in" > "$rule"
install -o root -g root -m 0644 "$rule" \
    /etc/polkit-1/rules.d/49-osx64-8570p.rules
install -d -o "$operator" -g "$(id -gn "$operator")" -m 0755 /var/lib/tftp/osx64
systemctl daemon-reload
echo 'Installed root-owned 8570p units and scoped operator rule; no service was started.'
