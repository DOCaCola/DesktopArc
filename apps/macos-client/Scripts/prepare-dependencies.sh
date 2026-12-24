#!/bin/bash
# SPDX-License-Identifier: MPL-2.0
# Prepare both architectures together, outside the Xcode build.
set -euo pipefail
script="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$script/../../.." && pwd)"
root="${ARC_APPLE_DEPS:-$repo/target/native-apple-deps}"
cache="${ARC_SOURCE_CACHE:-$repo/target/native-apple-sources}"
jobs="${ARC_JOBS:-4}"
export PATH="${ARC_TOOL_DIR:-/opt/homebrew/bin}:/usr/bin:/bin:/usr/sbin:/sbin"
export MACOSX_DEPLOYMENT_TARGET=15.0
export SDKROOT
SDKROOT=$(xcrun --sdk macosx --show-sdk-path)
host=$(uname -m)
case "$host" in
    arm64|x86_64) ;;
    *) echo "Unsupported build host $host" >&2; exit 1 ;;
esac
mkdir -p "$cache" "$(dirname "$root")"
if [[ ! -d "$cache/deps" ]]; then
    bash "$repo/native/tools/prepare.sh" "$cache/deps"
fi
if [[ ! -d "$cache/pugixml" ]]; then
    bash "$repo/native/tools/xml.sh" "$cache/pugixml"
fi
(cd "$repo/native" && shasum -a 256 -c "$cache/deps/.inputs")
(cd "$cache/pugixml" && shasum -a 256 -c .inputs)
if [[ -e "$root" ]]; then
    cmp "$script/prepare-dependencies.sh" "$root/recipe.sh"
    (cd "$root" && shasum -a 256 -c --quiet manifest.sha256)
    xcrun lipo "$root/$host/bin/protoc" -verify_arch "$host"
    exit 0
fi

# OpenSSL and Boost.Build use makefiles and shell scripts that need simple paths.
work=$(mktemp -d /tmp/desktoparc-deps.XXXXXXXX)
stage=$(mktemp -d "$root.stage.XXXXXXXX")
trap 'rm -rf -- "$work" "$stage"' EXIT
cp "$script/prepare-dependencies.sh" "$stage/recipe.sh"
mkdir -p "$stage/common/include" "$stage/licenses" "$stage/logs"
fetch() {
    local name="$1" digest="$2" url="$3" file
    file="$cache/${url##*/}"
    if [[ ! -f "$file" ]]; then
        curl --fail --location --proto '=https' --retry 3 "$url" -o "$work/archive"
        (cd "$work" && echo "$digest  archive" | shasum -a 256 -c -)
        mv "$work/archive" "$file"
    fi
    (cd "$cache" && echo "$digest  ${url##*/}" | shasum -a 256 -c -)
    mkdir "$work/$name"
    tar -xf "$file" -C "$work/$name" --strip-components=1
}
fetch protobuf 2c6a36c7b5a55accae063667ef3c55f2642e67476d96d355ff0acb13dbb47f09 \
    https://github.com/protocolbuffers/protobuf/releases/download/v21.12/protobuf-all-21.12.tar.gz
fetch openssl 809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03 \
    https://github.com/openssl/openssl/releases/download/openssl-3.5.10/openssl-3.5.10.tar.gz
fetch opus 6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1 \
    https://ftp.osuosl.org/pub/xiph/releases/opus/opus-1.6.1.tar.gz
fetch boost ea7b982002cc9dfbe59b0b217b206f470dc75f3de0bb2973d844118934d82411 \
    https://github.com/boostorg/boost/releases/download/boost-1.92.0/boost-1.92.0-b2-nodocs.tar.xz
json=9cca280a4d0ccf0c08f47a99aa71d1b0e52f8d03
if [[ ! -d "$cache/json.git" ]]; then
    git init --bare -q "$cache/json.git"
fi
if ! git -C "$cache/json.git" cat-file -e "$json^{commit}" 2>/dev/null; then
    git -C "$cache/json.git" fetch --depth 1 https://github.com/nlohmann/json.git "$json"
fi
mkdir "$work/json"
git -C "$cache/json.git" archive "$json" | tar -xf - -C "$work/json"
cp "$work/protobuf/LICENSE" "$stage/licenses/protobuf.txt"
cp "$work/openssl/LICENSE.txt" "$stage/licenses/openssl.txt"
cp "$work/opus/COPYING" "$stage/licenses/opus.txt"
cp "$work/boost/LICENSE_1_0.txt" "$stage/licenses/boost.txt"
cp "$work/json/LICENSE.MIT" "$stage/licenses/nlohmann-json.txt"
(
    trap 'tail -30 "$stage/logs/boost.log" >&3' ERR
    cd "$work/boost"
    ./bootstrap.sh --with-toolset=clang --without-libraries=python
    ./b2 headers
    cp -RL boost "$stage/common/include/"
) 3>&2 >"$stage/logs/boost.log" 2>&1
test -f "$stage/common/include/boost/beast.hpp"

build_package() {
    local package=$1 arch=$2 prefix=$3 build
    shift 3
    build="$work/build-$package-$arch"
    cmake -S "$work/$package" -B "$build" -G Ninja \
        -DCMAKE_POLICY_VERSION_MINIMUM=3.10 -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="$prefix" -DCMAKE_OSX_ARCHITECTURES="$arch" \
        -DCMAKE_OSX_DEPLOYMENT_TARGET="$MACOSX_DEPLOYMENT_TARGET" \
        -DCMAKE_SYSTEM_NAME=Darwin -DCMAKE_SYSTEM_PROCESSOR="$arch" \
        -DBUILD_SHARED_LIBS=OFF "$@"
    ninja -C "$build" -t commands >"$stage/logs/$package-$arch.commands"
    cmake --build "$build" --parallel "$jobs"
    cmake --install "$build"
}
build_package json "$host" "$stage/common" -DJSON_BuildTests=OFF -DJSON_Install=ON
for arch in arm64 x86_64; do
    prefix="$stage/$arch"
    generator=OFF
    if [[ "$arch" == "$host" ]]; then generator=ON; fi
    build_package protobuf "$arch" "$prefix" -Dprotobuf_BUILD_TESTS=OFF \
        -Dprotobuf_BUILD_SHARED_LIBS=OFF -Dprotobuf_BUILD_LIBPROTOC="$generator" \
        -Dprotobuf_BUILD_PROTOC_BINARIES="$generator" -Dprotobuf_WITH_ZLIB=OFF
    build_package opus "$arch" "$prefix" -DOPUS_BUILD_SHARED_LIBRARY=OFF \
        -DOPUS_BUILD_TESTING=OFF -DOPUS_BUILD_PROGRAMS=OFF
    (
        trap 'tail -30 "$stage/logs/openssl-$arch.log" >&3' ERR
        mkdir "$work/ssl-$arch"
        cd "$work/ssl-$arch"
        perl ../openssl/Configure "darwin64-$arch-cc" no-shared no-tests no-module \
            --prefix="$work/install-$arch" --libdir=lib --openssldir=/etc/ssl
        make -j "$jobs" build_libs
        make install_dev
        cp -R "$work/install-$arch/include/openssl" "$prefix/include/"
        cp "$work/install-$arch/lib/"{libssl,libcrypto}.a "$prefix/lib/"
    ) 3>&2 >"$stage/logs/openssl-$arch.log" 2>&1
    for lib in protobuf opus ssl crypto; do
        xcrun lipo "$prefix/lib/lib$lib.a" -verify_arch "$arch"
    done
done
test "$("$stage/$host/bin/protoc" --version)" = "libprotoc 3.21.12"
(
    cd "$stage"
    find arm64 x86_64 common licenses logs recipe.sh -type f -print0 |
        xargs -0 shasum -a 256 >manifest.sha256
)
test ! -e "$root"
mv "$stage" "$root"
echo "Prepared macOS libraries and $host protoc in $root"
