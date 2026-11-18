#!/usr/bin/env bash
set -euo pipefail

(( EUID == 0 )) || { echo 'The PXE system service must run this helper as root.' >&2; exit 1; }
[[ ${1:-} == ensure ]] || { echo "Usage: $0 ensure" >&2; exit 2; }

device=
for candidate in /sys/bus/usb/devices/*; do
    [[ -r $candidate/idVendor && -r $candidate/idProduct && -r $candidate/serial ]] || continue
    if [[ $(<"$candidate/idVendor") == 0b95 &&
          $(<"$candidate/idProduct") == 1790 &&
          $(<"$candidate/serial") == 006C1FF7D1B1FB ]]; then
        device=$candidate
        break
    fi
done
[[ -n $device ]] || { echo 'The expected UGREEN/ASIX USB Ethernet adapter is absent.' >&2; exit 1; }

if ! grep -q '^ax_usb_nic ' /proc/modules; then
    base=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
    driver=$base/driver/ax_usb_nic-$(uname -r).ko
    [[ -f $driver ]] || { echo "Missing saved ASIX module: $driver" >&2; exit 1; }
    module_kernel=$(modinfo -F vermagic "$driver" | cut -d' ' -f1)
    [[ $module_kernel == "$(uname -r)" ]] || {
        echo "ASIX module was built for $module_kernel, but this host runs $(uname -r). Rebuild the module." >&2
        exit 1
    }
    insmod "$driver"
fi

if [[ $(<"$device/bConfigurationValue") != 1 ]]; then
    echo 1 > "$device/bConfigurationValue"
    udevadm settle --timeout=15
fi
interface=$(basename "$device"):1.0
for (( attempt=0; attempt<50; attempt++ )); do
    [[ -d /sys/bus/usb/devices/$interface ]] && break
    sleep 0.1
done
[[ -d /sys/bus/usb/devices/$interface ]] || {
    echo 'The ASIX configuration-1 USB interface did not appear.' >&2
    exit 1
}
bound_driver=
if [[ -L /sys/bus/usb/devices/$interface/driver ]]; then
    bound_driver=$(readlink -f "/sys/bus/usb/devices/$interface/driver")
fi
if [[ $bound_driver != /sys/bus/usb/drivers/ax_usb_nic ]]; then
    if [[ -n $bound_driver ]]; then
        echo "$interface" > "$bound_driver/unbind"
    fi
    echo "$interface" > /sys/bus/usb/drivers/ax_usb_nic/bind
fi
for (( attempt=0; attempt<50; attempt++ )); do
    [[ -d /sys/class/net/enp0s13f0u1u4 ]] && exit 0
    sleep 0.1
done
echo 'ASIX driver did not expose the expected enp0s13f0u1u4 interface.' >&2
exit 1
