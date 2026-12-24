#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0
# Executed only in the disposable network namespace created by linksim.sh.
set -euo pipefail
test -f /.dockerenv
run=$1 profile=$2 scene=$3 seed=$4 cross=$5 power=$6 schedule=$7
shift 7
address=$(hostname -I | awk '{print $1}')
mkdir /results
chown linksim /results
# Preserve partial reports for failed runs. All emulated commands write to
# container-local storage so they never change output directory permissions.
trap 'cp -a /results/. /artifacts/' EXIT
grep Udp: /proc/net/snmp > "/results/$run.udp-send.before"
if [[ $cross == tcp ]]; then
    iperf3 --server --daemon --logfile "/results/$run.cross-server.log"
fi
if [[ -n "$schedule" || -n "$power" ]]; then
    if [[ -n "$schedule" ]]; then
        log="/results/$run.$schedule.log"
        emulator=(loss-test --mode "$schedule")
        iptables -A OUTPUT -p udp -j NFQUEUE --queue-num 0
        arc-linksim "${emulator[@]}" >"$log" 2>&1 &
    else
        log="/results/$run.powersave.log"
        mkfifo /run/radio-drain
        exec 3<>/run/radio-drain
        iptables -A OUTPUT -p udp -j NFQUEUE --queue-num 0
        timeout 145 arc-linksim powersave --sleep-ms "${power%,*}" --beacon-ms "${power#*,}" \
            --finish-fd 0 <&3 3>&- >"$log" 2>&1 &
    fi
    filter=$!
    for ((attempt=0;attempt<100;attempt++)); do
        [[ -s "$log" ]] && grep -qx ready "$log" && break
        kill -0 "$filter"
        sleep 0.02
    done
    grep -qx ready "$log"
fi
if [[ $cross == files ]]; then export ARC_LINKSIM_FILES=1; fi
timeout 130 arc-sender send --listen 0.0.0.0:7000 --scene "$scene" --seed "$seed" >"/results/$run.send.log" 2>&1 &
sender=$!
receive_scene() {
    timeout 125 runuser -u linksim -- "$@" -- bash -ec '
    run=$1 profile=$2 address=$3
    if [[ $4 == files ]]; then export ARC_LINKSIM_FILES=1; fi
    if [[ $4 == tcp ]]; then
        iperf3 --forceflush --client "$address" --reverse --time 600 >"/results/$run.cross.log" 2>&1 &
        cross=$!
        trap "kill $cross" EXIT
    fi
    grep Udp: /proc/net/snmp > "/results/$run.udp-receive.before"
    status=0
    arc-receiver receive --connect "$address:7000" --profile "$profile" --out "/results/$run.json" 2>"/results/$run.receive.log" || status=$?
    grep Udp: /proc/net/snmp > "/results/$run.udp-receive.after"
    cat /proc/net/dev > "/results/$run.dev-receive.after"
    if [[ -n "$5" ]]; then
        # Keep the emulated interfaces alive until all packet verdicts have
        # reached the kernel. The outer timeout also bounds this wait.
        touch "/results/$run.receiver-finished"
        while [[ ! -e "/results/$run.filter-finished" ]]; do sleep 0.02; done
    fi
    exit "$status"
' bash "$run" "$profile" "$address" "$cross" "$power$schedule"
}
sender_status=0 receiver_status=0 filter_status=0
receive_scene "$@" &
receiver=$!
wait "$sender" || sender_status=$?
if ((sender_status != 0)); then
    grep Udp: /proc/net/snmp > "/results/$run.udp-send.failure"
    if [[ -r /proc/net/netfilter/nfnetlink_queue ]]; then
        cat /proc/net/netfilter/nfnetlink_queue > "/results/$run.netfilter.failure"
    fi
fi
if [[ -n "$schedule" || -n "$power" ]]; then
    # The receiver waits inside its namespace, even on an endpoint error.
    # A launcher failure or timeout can also end it before that handshake.
    while [[ ! -e "/results/$run.receiver-finished" ]] && kill -0 "$receiver" 2>/dev/null; do
        sleep 0.02
    done
    if [[ -n "$power" ]]; then
        printf D >&3
        exec 3>&-
        wait "$filter" || filter_status=$?
        if ((filter_status == 0)) && ! grep -Eq '^drained [0-9]+ [0-9]+$' "$log"; then
            filter_status=1
        fi
    else
        if kill "$filter"; then
            wait "$filter" || filter_status=$?
            if ((filter_status == 143)); then filter_status=0; fi
        else
            wait "$filter" || filter_status=$?
            if ((filter_status == 0)); then filter_status=1; fi
        fi
    fi
    touch "/results/$run.filter-finished"
fi
wait "$receiver" || receiver_status=$?
printf 'sender %d\nreceiver %d\nfilter %d\n' "$sender_status" "$receiver_status" "$filter_status" >"/results/$run.exit"
((sender_status == 0 && receiver_status == 0 && filter_status == 0))
if [[ "$cross" == tcp ]]; then
    grep -q 'connected to' "/results/$run.cross.log"
fi
test -s "/results/$run.json"
grep Udp: /proc/net/snmp > "/results/$run.udp-send.after"
cat /proc/net/dev > "/results/$run.dev-send.after"
