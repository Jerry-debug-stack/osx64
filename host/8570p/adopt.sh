#!/usr/bin/env bash
set -euo pipefail

(( EUID == 0 )) || { echo 'Run this one-time transition through pkexec.' >&2; exit 1; }
unit=osx64-8570p-pxe.service
old_config=/var/lib/tftp/osx64/dnsmasq.conf
pid_file=/var/lib/tftp/osx64/dnsmasq.pid

if systemctl is-active --quiet "$unit"; then
    echo 'PXE is already managed by systemd.'
    exit 0
fi

if [[ ! -r $pid_file ]]; then
    if pgrep -x dnsmasq >/dev/null; then
        echo 'A dnsmasq process exists but the old PXE PID file is missing; inspect it manually.' >&2
        exit 1
    fi
    systemctl start "$unit"
    exit
fi

read -r pid < "$pid_file"
[[ $pid =~ ^[0-9]+$ && -r /proc/$pid/cmdline ]] || {
    echo 'The old PXE PID file is stale; no process was stopped.' >&2
    exit 1
}
command_line=$(tr '\0' ' ' < "/proc/$pid/cmdline")
[[ $command_line == "/usr/bin/dnsmasq --conf-file=$old_config " ]] || {
    echo 'The PID does not identify the expected PXE-only dnsmasq; no process was stopped.' >&2
    exit 1
}

kill -TERM "$pid"
for (( attempt=0; attempt<30; attempt++ )); do
    if ! kill -0 "$pid" 2>/dev/null; then break; fi
    sleep 0.1
done
if kill -0 "$pid" 2>/dev/null; then
    echo 'The old dnsmasq did not exit; new service was not started.' >&2
    exit 1
fi
rm -f -- "$pid_file"

if systemctl start "$unit"; then
    sleep 1
    if systemctl is-active --quiet "$unit"; then
        echo 'PXE DHCP/TFTP is now supervised by systemd.'
        exit 0
    fi
fi

systemctl stop "$unit" || true
/usr/bin/dnsmasq --conf-file="$old_config" || {
    echo 'New PXE service failed and the old dnsmasq could not be restored.' >&2
    exit 1
}
echo 'New PXE service failed; restored the old dnsmasq.' >&2
exit 1
