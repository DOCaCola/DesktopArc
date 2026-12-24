#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0
# Run only in a dedicated container. The queue handles local simulator traffic.
set -euo pipefail
test -f /.dockerenv
cd /results
# These peers stop as soon as the repaired stream delivers a full picture.
export ARC_LIVE_FRAME_LOG=1
mode=$1
sender=$2
receiver=$3
name=$sender-$receiver-$mode
/cpp loss-test --mode "$mode" >"$name.events" 2>"$name.error" &
queue=$!
for i in {1..100}; do
    [[ -s "$name.events" ]] && grep -q '^ready' "$name.events" && break
    kill -0 "$queue"
    sleep .05
done
grep -q '^ready' "$name.events"
iptables -A OUTPUT -o lo -p udp -j NFQUEUE --queue-num 0
: >"$name.receive"
"/$sender" send --scene standard --seed 1 >"$name.send" 2>&1 &
tx=$!
"/$receiver" receive --connect 127.0.0.1:7000 --out "$name.json" --profile recovery >"$name.receive" 2>&1 &
rx=$!
for i in {1..300}; do
    for pid in "$queue" "$tx" "$rx"; do kill -0 "$pid"; done
    if grep -q 'frame_rx,.*,[1-9][0-9]*,[0-9]*,\(1\|true\),\(1\|true\)$' "$name.receive" &&
        grep -q 'frame_rx,.*,[1-9][0-9]*,[0-9]*,\(1\|true\),\(0\|false\)$' "$name.receive"; then
        sleep .25
        break
    fi
    sleep .05
done
kill "$rx" "$tx" "$queue"
wait
python3 /tests/recovery.py "$name"
