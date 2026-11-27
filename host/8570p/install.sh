#!/usr/bin/env bash
set -euo pipefail

(( EUID == 0 )) || { echo 'Run once as root: sudo bash host/8570p/install.sh jerry' >&2; exit 1; }
(( $# >= 1 && $# <= 3 )) || { echo "usage: $0 USER [ASIX_MODULE] [HOST_CONFIG_DIR]" >&2; exit 2; }
operator=$1
[[ $operator =~ ^[a-z_][a-z0-9_-]*$ ]] && getent passwd "$operator" >/dev/null || {
    echo 'Invalid local operator account.' >&2
    exit 2
}
base=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd -- "$base/../.." && pwd)
[[ $repo != *[$'\n\r\t ']* && $(stat -c %U "$repo") == "$operator" ]] || {
    echo 'The operator must own the osx64 checkout used for PXE staging.' >&2
    exit 2
}
module=${2:-$repo/target/asix-driver-src/ax_usb_nic.ko}
host_config=${3:-$repo/../8570p-network-notes}
[[ -f $module ]] || { echo "Missing ASIX module: $module" >&2; exit 1; }
[[ $(modinfo -F name "$module") == ax_usb_nic ]] || {
    echo 'The supplied module is not ax_usb_nic.' >&2
    exit 1
}
[[ $(modinfo -F vermagic "$module" | cut -d' ' -f1) == "$(uname -r)" ]] || {
    echo 'The ASIX module does not match the running host kernel.' >&2
    exit 1
}
network_source=$base/network.sh
rules_source=
if [[ -e $host_config/network.sh || -e $host_config/router.nft ]]; then
    [[ -f $host_config/network.sh && -f $host_config/router.nft ]] || {
        echo 'Host forwarding setup needs both network.sh and router.nft.' >&2
        exit 1
    }
    network_source=$host_config/network.sh
    rules_source=$host_config/router.nft
fi
bash -n "$base/link.sh" "$network_source" "$base/control.sh" "$base/devnet"
dnsmasq --test --conf-file="$base/dnsmasq.conf"

libexec=/usr/local/libexec/osx64-8570p
config=/etc/osx64-8570p
install -d -o root -g root -m 0755 "$libexec" "$libexec/driver" "$config" \
    /etc/polkit-1/rules.d
install -o root -g root -m 0755 "$base/link.sh" "$base/control.sh" \
    "$libexec/"
install -o root -g root -m 0755 "$network_source" "$libexec/network.sh"
rm -f -- "$libexec/adopt.sh"
if [[ -n $rules_source ]]; then
    install -o root -g root -m 0644 "$rules_source" "$libexec/router.nft"
else
    rm -f -- "$libexec/router.nft"
fi
install -o root -g root -m 0644 "$module" "$libexec/driver/ax_usb_nic-$(uname -r).ko"
install -o root -g root -m 0644 "$base/dnsmasq.conf" "$config/dnsmasq.conf"
env_file=$(mktemp)
trap 'rm -f -- "$env_file"' EXIT
printf 'OSX64_REPO=%s\nOSX64_OPERATOR=%s\n' "$repo" "$operator" > "$env_file"
install -o root -g root -m 0644 "$env_file" "$config/controller.env"
install -o root -g root -m 0644 "$base/osx64-8570p.service" \
    /etc/systemd/system/
install -o root -g root -m 0644 "$base/99-osx64-serial.rules" \
    /etc/udev/rules.d/99-osx64-serial.rules

# The operator may manage these root-owned units. None of their
# executable scripts or configuration files are read from the writable repo.
rule=$(mktemp)
trap 'rm -f -- "$rule"' EXIT
sed "s/@OPERATOR@/$operator/g" "$base/operator.rules.in" > "$rule"
install -o root -g root -m 0644 "$rule" \
    /etc/polkit-1/rules.d/49-osx64-8570p.rules
install -d -o "$operator" -g "$(id -gn "$operator")" -m 0755 /var/lib/tftp/osx64
systemctl daemon-reload
udevadm control --reload-rules
udevadm trigger --subsystem-match=tty --action=add || true

# Some container/desktop setups do not materialize the tty node even though
# the pl2303 device exists in sysfs.  Create it only as a fallback.
if [[ -e /sys/class/tty/ttyUSB0/dev && ! -e /dev/ttyUSB0 ]]; then
    read -r major minor < <(tr ':' ' ' < /sys/class/tty/ttyUSB0/dev)
    mknod /dev/ttyUSB0 c "$major" "$minor"
    chmod 0666 /dev/ttyUSB0
fi
if [[ ! -e /dev/osx64-serial && -e /dev/ttyUSB0 ]]; then
    ln -s ttyUSB0 /dev/osx64-serial
fi

# Migrate from the split PXE/router/publisher units to one controller.
systemctl stop osx64-8570p-pxe.service osx64-8570p-router.service \
    osx64-8570p-publish.timer 2>/dev/null || true
systemctl disable osx64-8570p-pxe.service \
    osx64-8570p-publish.timer 2>/dev/null || true
systemctl reset-failed osx64-8570p-pxe.service \
    osx64-8570p-router.service 2>/dev/null || true
rm -f /etc/systemd/system/osx64-8570p-pxe.service \
      /etc/systemd/system/osx64-8570p-router.service \
      /etc/systemd/system/osx64-pxe-publish@.service \
      /etc/systemd/system/osx64-8570p-publish.service \
      /etc/systemd/system/osx64-8570p-publish.timer
systemctl daemon-reload
systemctl enable osx64-8570p.service >/dev/null
# enable/start alone does not replace an already-running controller.
systemctl restart osx64-8570p.service
echo 'Installed 8570p controller; PXE, router and publish control are running.'
