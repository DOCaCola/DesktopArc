#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0
# Local-only. NET_ADMIN is scoped to the disposable container's private namespace.
set -euo pipefail
repo="$(cd "$(dirname "$0")/../.." && pwd)"
out="${ARC_BUILD:-$repo/target/native-linux}"
image=$(cat "$out/image.id")
network=$(docker network create --internal "arc-paths-$$")
trap 'docker network rm "$network" >/dev/null' EXIT
results=$(mktemp -d "$out/paths.XXXXXXXX")
echo "Writing $results"
run=(docker run --rm --network "$network" --cap-add=NET_ADMIN
    -v "$repo/native/tests:/tests:ro" -v "$out/release/arc-linksim:/cpp:ro"
    -v "$out/release/session-test:/session-test:ro")
docker run --network=none --rm --cap-add=NET_ADMIN \
    -v "$out/release/ice-test:/ice-test:ro" -v "$repo/native/tests:/tests:ro" "$image" \
    timeout 60 python3 /tests/interfaces.py /ice-test
# Test route selection entirely inside a disposable namespace. These
# two TEST-NET gateways have no path to the host or any physical router.
docker run --network=none --rm --cap-add=NET_ADMIN -v "$out/release/portmap-test:/portmap:ro" "$image" \
    bash -ec '
        ip address add 192.0.2.1/24 dev lo
        ip route add default via 192.0.2.2 dev lo metric 200
        ip route add default via 192.0.2.3 dev lo metric 100
        /portmap 192.0.2.3
        ip route del default via 192.0.2.3 dev lo metric 100
        /portmap 192.0.2.2
    '
pairs=(cpp-cpp)
if [[ $# == 1 ]]; then
    # Optional external, instrumented simulator for migration checks.
    run+=(-v "$1:/ref:ro")
    pairs+=(cpp-ref ref-cpp ref-ref)
fi
for pair in "${pairs[@]}"; do
    for mode in once retry expire; do
        "${run[@]}" -v "$results:/results" "$image" bash /tests/recovery.sh "$mode" "${pair%-*}" "${pair#*-}"
    done
done
for policy in available blocked; do
    mkdir "$results/$policy"
    "${run[@]}" -v "$results/$policy:/results" -w /results "$image" bash -ec '
        if [[ $1 == blocked ]]; then
            iptables -A OUTPUT -p udp --dport 39478 -j ACCEPT
            iptables -A OUTPUT -p udp --sport 39478 -j ACCEPT
            iptables -A OUTPUT -p udp --sport 45400:45499 --dport 45400:45499 -j ACCEPT
            iptables -A OUTPUT -p udp --sport 45400:45499 --dport 39500 -j ACCEPT
            iptables -A OUTPUT -p udp -j DROP
        fi
        for mode in udp tcp tls proxy-tcp proxy-tls proxy-cut-tls untrusted-tls proxy-bad-tls bad-turn-tls remote-tls proxy-blackhole-tls; do
            tcpdump --immediate-mode -i any -s 128 -U -w "$mode.pcap" "ip or ip6" >"$mode.stats" 2>&1 &
            cap=$!
            for i in {1..100}; do
                grep -q "listening on" "$mode.stats" && break
                kill -0 "$cap"
                sleep .05
            done
            grep -q "listening on" "$mode.stats"
            python3 /tests/relay.py /session-test "$mode" >"$mode.log" 2>&1 || { tail -12 "$mode.log"; exit 1; }
            kill -INT "$cap"
            wait "$cap"
        done
        iptables -nvxL OUTPUT > filter.log
        python3 /tests/routes.py /results
    ' bash "$policy"
done
