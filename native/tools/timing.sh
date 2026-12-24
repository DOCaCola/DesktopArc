#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0
set -euo pipefail
repo="$(cd "$(dirname "$0")/../.." && pwd)"
out="${ARC_BUILD:-$repo/target/native-linux}"
results=$(mktemp -d "$out/timing.XXXXXXXX")
echo "Writing $results"
docker run --network none --rm -v "$repo/native/tests:/tests:ro" \
    -v "$out/release/timing-test:/timing:ro" -v "$results:/results" "$(cat "$out/image.id")" \
    bash -ec 'python3 /tests/relay.py /timing direct udp tcp tls proxy-tcp proxy-tls >/results/trace.txt
              python3 /tests/timing.py /results/trace.txt > /results/report.json'
