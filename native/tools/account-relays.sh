#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0
# Start a fresh isolated broker and TURN server for each allocation type.
set -euo pipefail
repo="$(cd "$(dirname "$0")/../.." && pwd)"
out="${ARC_BUILD:-$repo/target/native-linux}"
mode=${1:-release}
case "$mode" in release|sanitize) ;; *) exit 2 ;; esac
if (( $# )); then shift; fi
if [[ $# == 0 ]]; then set -- udp tcp tls; fi
for protocol in "$@"; do
    case "$protocol" in udp|tcp|tls) ;; *) exit 2 ;; esac
    echo "Testing account with TURN $protocol"
    docker run --rm --network none --cpu-shares=64 \
        -v "$out/$mode/arc-broker:/broker:ro" -v "$out/$mode/arc-probe:/probe:ro" \
        -v "$out/$mode/probe-host-test:/peer:ro" -v "$repo/native/tests/account_probe.py:/account.py:ro" \
        -v "$repo/native/tests/fixtures:/fixtures:ro" "$(cat "$out/image.id")" \
        timeout 65 python3 -Bu /account.py /broker /peer /probe /fixtures "$protocol"
done
