#!/bin/bash
# SPDX-License-Identifier: MPL-2.0
# Build each slice independently so Intel and Apple Silicon can use different
# dependency prefixes. Leave the last completed archive intact on failure.
set -euo pipefail
app="$(cd "$(dirname "$0")/.." && pwd)"
repo="$(cd "$app/../.." && pwd)"
native="$repo/native"
export PATH="${ARC_TOOL_DIR:-/opt/homebrew/bin}:/usr/bin:/bin:/usr/sbin:/sbin"
config="${CONFIGURATION:-Release}"
output="$app/Build/Native/$config"
cache="${ARC_SOURCE_CACHE:-$repo/target/native-apple-sources}"
deps="${ARC_APPLE_DEPS:-$repo/target/native-apple-deps}"
host=$(uname -m)
mkdir -p "$output"
if [[ ! -f "$cache/deps/.inputs" || ! -f "$cache/pugixml/.inputs" ]]; then
    echo "Missing native source exports. Run Scripts/prepare-dependencies.sh." >&2
    exit 1
fi
(cd "$native" && shasum -a 256 -c "$cache/deps/.inputs")
(cd "$cache/pugixml" && shasum -a 256 -c .inputs)
archives=()
read -r -a architectures <<<"${ARCHS:-$(uname -m)}"
for arch in "${architectures[@]}"; do
    case "$arch" in
        arm64) prefix="${ARC_PREFIX_ARM64:-}" ;;
        x86_64) prefix="${ARC_PREFIX_X86_64:-}" ;;
        *) echo "Unsupported macOS architecture $arch" >&2; exit 1 ;;
    esac
    protoc="${ARC_PROTOC:-}"
    options=("-DCMAKE_PREFIX_PATH=$prefix")
    if [[ -z "$prefix" ]]; then
        if [[ ! -f "$deps/manifest.sha256" ]]; then
            echo "Missing $arch libraries. Run Scripts/prepare-dependencies.sh." >&2
            exit 1
        fi
        cmp "$app/Scripts/prepare-dependencies.sh" "$deps/recipe.sh"
        # Pin the architecture-specific libraries before configuring the
        # transport, which performs its own OpenSSL discovery on macOS.
        prefix="$deps/$arch"
        options=("-DCMAKE_PREFIX_PATH=$prefix;$deps/common"
                 "-DOPENSSL_ROOT_DIR=$prefix"
                 "-DOPENSSL_INCLUDE_DIR=$prefix/include"
                 "-DProtobuf_INCLUDE_DIR=$prefix/include"
                 "-DProtobuf_LIBRARY_RELEASE=$prefix/lib/libprotobuf.a"
                 "-DOPUS_INCLUDE_DIR=$prefix/include"
                 "-DOPUS_LIBRARY=$prefix/lib/libopus.a"
                 "-DARC_BOOST_HEADERS=$deps/common/include"
                 "-Dnlohmann_json_DIR=$deps/common/share/cmake/nlohmann_json")
        protoc="${protoc:-$deps/$host/bin/protoc}"
    fi
    if [[ -n "$protoc" ]]; then
        options+=("-DProtobuf_PROTOC_EXECUTABLE=$protoc")
    fi
    # CMake caches resolved headers and libraries independently of the prefix.
    key=$(printf '%s\n' "${options[@]}" "$cache" | shasum -a 256 | cut -c1-16)
    build="$output/$arch-$key"
    cmake -S "$native" -B "$build" -G Ninja \
        -DCMAKE_BUILD_TYPE="$config" -DCMAKE_OSX_ARCHITECTURES="$arch" \
        -DCMAKE_OSX_DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET:-15.0}" \
        "${options[@]}" -DARC_RTC_SOURCE="$cache/deps" \
        -DARC_XML_SOURCE="$cache/pugixml" -DBUILD_TESTING=OFF -DARC_APPLE_CLIENT_ARCHIVE=ON
    cmake --build "$build" --target arc-apple-client --parallel "${ARC_JOBS:-4}"
    archives+=("$build/libDesktopArcCore.a")
done
stage=$(mktemp -d "$output/stage.XXXXXXXX")
trap 'rm -rf -- "$stage"' EXIT
xcrun lipo -create "${archives[@]}" -output "$stage/libDesktopArcCore.a"
xcrun lipo "$stage/libDesktopArcCore.a" -verify_arch "${architectures[@]}"
mv "$stage/libDesktopArcCore.a" "$output/libDesktopArcCore.a"
