#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0
# Package the offline Linux build. Never copy a checkout, database or key.
set -euo pipefail
repo="$(cd "$(dirname "$0")/../.." && pwd)"
out="${ARC_BUILD:-$repo/target/native-linux}"
tag="${1:-desktoparc-broker:trial}"
image=$(cat "$out/image.id")
test -s "$out/release.audit"
grep -q '100% tests passed' "$out/release.ctest"
stage=$(mktemp -d "$out/runtime.XXXXXXXX")
trap 'rm -rf -- "$stage"' EXIT
docker run --network=none --rm -v "$out:/build:ro" -v "$stage:/runtime" "$image" bash -ec '
    set -o pipefail
    cd /build
    grep "  release/arc-broker$" release.linkage | sha256sum --check
    cd /
    install -D -m 755 /build/release/arc-broker /runtime/usr/bin/arc-broker
    strip /runtime/usr/bin/arc-broker
    install -d -m 700 -o 10001 -g 10001 /runtime/data
    install -d /runtime/config
    ldd /runtime/usr/bin/arc-broker >/tmp/dependencies
    ! grep -q "not found" /tmp/dependencies
    awk "/=> \// {print \$3} /^\s*\// {print \$1}" /tmp/dependencies | while read -r lib; do
        cp --parents -L "$lib" /runtime/
    done
    loader=$(readelf -l /runtime/usr/bin/arc-broker | sed -n "s/.*interpreter: \([^]]*\)\].*/\1/p")
    cp --parents -L "$loader" /runtime/
    for package in libc6 libgcc-s1 libstdc++6 libssl3t64 libsqlite3-0 libargon2-1 libboost1.83-dev libtomlplusplus-dev nlohmann-json3-dev; do
        if test -f "/usr/share/doc/$package/copyright"; then
            cp -L --parents "/usr/share/doc/$package/copyright" /runtime/
        fi
    done
'
docker build --network=none -t "$tag" -f "$repo/native/broker/Dockerfile" "$stage"
docker image inspect "$tag" --format '{{.Id}} {{.Config.User}} {{.Size}}' | tee "$out/broker-image.txt"
