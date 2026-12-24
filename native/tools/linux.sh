#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0
set -euo pipefail
repo="$(cd "$(dirname "$0")/../.." && pwd)"
out="${ARC_BUILD:-$repo/target/native-linux}"
tag=desktoparc-native:trial
mkdir -p "$out"
if [[ ! -s "$out/image.id" ]]; then
    docker build -t "$tag" - < "$repo/native/linksim/Dockerfile"
    docker image inspect "$tag" --format '{{.Id}}' > "$out/image.id"
fi
image=$(cat "$out/image.id")
docker image inspect "$image" >/dev/null
# Only mount the native source, schema and the output directory.
volumes=(-v "$repo/native:/src/native:ro" -v "$repo/crates/core/arc-proto/proto:/src/crates/core/arc-proto/proto:ro" -v "$out:/build" -w /build)
if [[ ! -d "$out/deps" ]]; then
    docker run --rm "${volumes[@]}" "$image" bash /src/native/tools/prepare.sh /build/deps | tee "$out/fetch.log"
fi
if [[ ! -d "$out/pugixml" ]]; then
    docker run --rm "${volumes[@]}" "$image" bash /src/native/tools/xml.sh /build/pugixml | tee "$out/xml.log"
fi
if [[ ! -e "$out/boost-headers/boost/beast.hpp" ]]; then
    # Download the headers selected by the signed package index in the pinned
    # image. Never run package hooks or mount a system Boost installation.
    docker run --rm -v "$out:/build" -w /tmp "$image" bash -ec '
        apt-get download libboost1.83-dev=1.83.0-2.1ubuntu3.3
        sha256sum *.deb
        dpkg-deb -x *.deb boost
        mv boost/usr/include /build/boost-headers
    ' | tee "$out/boost.log"
fi
if [[ ! -e "$out/toml-headers/toml++/toml.hpp" ]]; then
    docker run --rm -v "$out:/build" -w /tmp "$image" bash -ec '
        apt-get download libtomlplusplus-dev=3.4.0+ds-0.2build1
        sha256sum *.deb
        dpkg-deb -x *.deb toml
        mv toml/usr/include /build/toml-headers
    ' | tee "$out/toml.log"
fi
config=release
sanitize=OFF
if [[ "${1:-}" == sanitize ]]; then
    config=sanitize
    sanitize=ON
fi
offline() {
    docker run --network=none --rm "${volumes[@]}" "$image" "$@"
}
offline bash -ec 'cd /src/native && sha256sum --check /build/deps/.inputs'
revision=$(git -C "$repo" rev-parse --short=7 HEAD)
if [[ -n $(git -C "$repo" --no-optional-locks status --porcelain) ]]; then revision+=", modified"; fi
offline bash -ec 'cd /build/pugixml && sha256sum --check .inputs'
offline cmake -G Ninja -B "$config" -S /src/native -DARC_RTC_SOURCE=/build/deps \
    -DARC_TOML_HEADERS=/build/toml-headers -DARC_BOOST_HEADERS=/build/boost-headers -DARC_REVISION="$revision" -DCMAKE_BUILD_TYPE=Release -DARC_SANITIZE="$sanitize"
offline python3 /src/native/tools/audit.py "$config" | tee "$out/$config.audit"
offline cmake --build "$config" --parallel "${ARC_JOBS:-4}"
# ICE requires a non-loopback interface. The temporary bridge has no external route.
network=$(docker network create --internal "arc-session-$$")
trap 'docker network rm "$network" >/dev/null' EXIT
# The entire suite shares one namespace. Keep ephemeral client ports (including
# TCP sockets in TIME_WAIT) out of the TURN, proxy, probe and host fixtures.
docker run --network="$network" --rm --sysctl net.ipv4.ip_local_reserved_ports=39478-39480,39500,40401-40499,45400-45499 \
    "${volumes[@]}" "$image" \
    ctest --test-dir "$config" --output-on-failure | tee "$out/$config.ctest"
offline bash -ec '
    for binary in "$1"/arc-linksim "$1"/arc-probe "$1"/arc-broker "$1"/*-test; do
        sha256sum "$binary"
        ldd "$binary"
    done
' bash "$config" > "$out/$config.linkage"
