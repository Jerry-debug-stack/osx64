#!/usr/bin/env bash
# One root-owned controller for PXE, router and release activation.
set -euo pipefail

(( EUID == 0 )) || { echo 'control.sh must run as root' >&2; exit 1; }
base=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=${OSX64_REPO:?missing installed checkout path}
operator=${OSX64_OPERATOR:?missing installed operator}
[[ $repo == /* && -d $repo ]] || { echo 'Invalid checkout path' >&2; exit 1; }
operator_group=$(id -gn "$operator")
state=/run/osx64-8570p
requests=$state/requests
processing=$state/processing
results=$state/results
dnsmasq_pid=
cleaned=0

valid_release() {
    [[ $1 =~ ^[A-Za-z0-9][A-Za-z0-9._-]*$ && $1 != *..* ]]
}

cleanup() {
    (( cleaned )) && return 0
    cleaned=1
    trap - INT TERM EXIT
    if [[ -n $dnsmasq_pid ]] && kill -0 "$dnsmasq_pid" 2>/dev/null; then
        kill -TERM "$dnsmasq_pid" 2>/dev/null || true
        wait "$dnsmasq_pid" 2>/dev/null || true
    fi
    "$base/network.sh" router-off >/dev/null 2>&1 || true
    rm -rf -- "$state"
}

reply() {
    local token=$1 status=$2 tmp
    tmp=$(mktemp "$results/.reply.XXXXXXXX") || return 1
    printf '%s\n' "$status" > "$tmp"
    chgrp "$operator_group" -- "$tmp"
    chmod 0640 -- "$tmp"
    mv -- "$tmp" "$results/$token"
    find "$results" -maxdepth 1 -type f -mmin +10 -delete
}

run() {
    umask 027
    rm -rf -- "$state"
    mkdir -p -- "$requests" "$processing" "$results"
    chgrp "$operator_group" -- "$state" "$results"
    chmod 0750 -- "$state" "$results"
    chmod 0700 -- "$processing"
    chown "$operator" -- "$requests"
    chmod 0700 -- "$requests"
    : > "$state/operation.log"
    chgrp "$operator_group" -- "$state/operation.log"
    chmod 0640 -- "$state/operation.log"

    "$base/network.sh" prepare
    dnsmasq --keep-in-foreground --pid-file --log-facility=- \
        --conf-file=/etc/osx64-8570p/dnsmasq.conf &
    dnsmasq_pid=$!
    sleep 0.2
    kill -0 "$dnsmasq_pid" 2>/dev/null || {
        echo 'dnsmasq failed to start' >&2
        exit 1
    }
    # Remove a stale table/rule left by an older split service or a previous
    # controller lifetime before claiming the target route.
    "$base/network.sh" router-off >/dev/null 2>&1 || true
    "$base/network.sh" router-on || \
        echo 'router setup failed; PXE is still running' >&2
    trap cleanup INT TERM EXIT
    echo 'osx64 controller ready'

    while :; do
        handled=0
        for request in "$requests"/*.req; do
            [[ -e $request || -L $request ]] || continue
            claimed=$processing/${request##*/}
            mv -- "$request" "$claimed" || continue
            if [[ ! -f $claimed || -L $claimed ||
                  $(stat -c %U -- "$claimed") != "$operator" ||
                  $(stat -c %s -- "$claimed") -gt 256 ]]; then
                rm -rf -- "$claimed"
                continue
            fi
            handled=1
            action= id= token=
            IFS=' ' read -r action id token < "$claimed" || true
            printf 'request [%s] [%s] [%s]\n' "$action" "$id" "$token" \
                >> "$state/operation.log"
            rm -f -- "$claimed"
            [[ $token =~ ^[0-9]+-[0-9]+$ ]] || continue
            status=bad-request
            case "$action:$id" in
                publish:*|use:*|delete:*)
                    valid_release "$id" || {
                        reply "$token" "$status"
                        continue
                    }
                    if [[ $action == publish ]]; then
                        command=(runuser -u "$operator" -- "$repo/host/8570p/publish-pxe.sh" "$id")
                        if "${command[@]}" >>"$state/operation.log" 2>&1; then status=ok; else status=failed; fi
                    elif [[ $action == use ]]; then
                        command=(runuser -u "$operator" -- "$repo/host/8570p/use-pxe.sh" "$id")
                        if "${command[@]}" >>"$state/operation.log" 2>&1; then status=ok; else status=failed; fi
                    else
                        target=/var/lib/tftp/osx64/releases/$id
                        if [[ ! -d $target ]]; then
                            status=missing
                        elif [[ $(cat /var/lib/tftp/osx64/CURRENT 2>/dev/null) == "$id" ]]; then
                            status=current
                        elif rm -rf -- "$target"; then
                            status=ok
                        else
                            status=failed
                        fi
                    fi
                    ;;
                cleanup-old:*)
                    systemctl stop osx64-8570p-pxe.service \
                        osx64-8570p-router.service 2>/dev/null || true
                    systemctl reset-failed osx64-8570p-pxe.service \
                        osx64-8570p-router.service 2>/dev/null || true
                    systemctl daemon-reload 2>/dev/null || true
                    status=ok
                    ;;
                quit:*)
                    status=ok
                    break 2
                    ;;
            esac
            reply "$token" "$status"
        done
        (( handled )) || sleep 0.1
    done
    cleanup
}

stop() {
    cleanup
}

case ${1:-} in
    run) run ;;
    stop) stop ;;
    *) echo 'usage: control.sh run|stop' >&2; exit 2 ;;
esac
