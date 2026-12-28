#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0
# Build the Windows host libraries, programs and tests on Windows x64.
# Run it from an MSYS2 shell with cmake, ninja, git, curl, perl, make, patch and
# a Windows Python in PATH. Everything else is downloaded into the output tree.
set -euo pipefail
repo=$(cygpath -m "$(cd "$(dirname "$0")/../.." && pwd)")
out=$(cygpath -m "${ARC_WINDOWS_BUILD:-$repo/target/native-windows}")
cache=$(cygpath -m "${ARC_SOURCE_CACHE:-$repo/target/native-windows-sources}")
jobs="${ARC_JOBS:-$(nproc)}"
prefix="$out/x86_64"
build="$out/build-x86_64"
work="$out/work"
target=x86_64-w64-mingw32
sdk=llvm-mingw-20261215-ucrt-x86_64

# The exported sources and their patches have LF line endings.
export GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=core.autocrlf GIT_CONFIG_VALUE_0=false
mkdir -p "$out" "$cache" "$prefix/lib" "$prefix/include"

fetch() {
    local file=$1 digest=$2 url=$3
    if [[ ! -f "$cache/$file" ]]; then
        curl --fail --location --proto '=https' --retry 3 "$url" -o "$cache/$file.part"
        mv "$cache/$file.part" "$cache/$file"
    fi
    (cd "$cache" && echo "$digest  $file" | sha256sum -c -)
}
extract() {
    local package=$1 file=$2
    rm -rf -- "${work:?}/$package"
    mkdir -p "$work/$package"
    (cd "$work/$package" && tar -xf "$(cygpath -u "$cache/$file")" --strip-components=1)
}

fetch "$sdk.zip" 3a8a99a53ba23f48e8f9c41214e3170a97aeb1b0b7d9dd2eb4e2c514669a2797 \
    "https://github.com/mstorsjo/llvm-mingw/releases/download/20261215/$sdk.zip"
if [[ ! -d "$out/$sdk" ]]; then
    (cd "$out" && cmake -E tar xf "$cache/$sdk.zip")
fi
PATH="$(cygpath -u "$out/$sdk/bin"):$PATH"
export PATH
"$target-clang++" --version

common=(-G Ninja -DCMAKE_BUILD_TYPE=Release
        -DCMAKE_C_COMPILER="$out/$sdk/bin/$target-clang.exe"
        -DCMAKE_CXX_COMPILER="$out/$sdk/bin/$target-clang++.exe"
        -DCMAKE_RC_COMPILER="$out/$sdk/bin/$target-windres.exe"
        -DCMAKE_EXE_LINKER_FLAGS=-static -DCMAKE_POLICY_VERSION_MINIMUM=3.10
        -DCMAKE_INSTALL_PREFIX="$prefix")
install_package() {
    local package=$1
    shift
    cmake -S "$work/$package" -B "$work/build-$package" "${common[@]}" "$@"
    cmake --build "$work/build-$package" --parallel "$jobs"
    cmake --install "$work/build-$package"
}

# Rebuild the libraries when their versions, options or patches change.
recipe=$({
    sed '/^# End of library recipe/q' "$repo/native/tools/windows.sh"
    cat "$repo/native/cmake/opus/opus-neon.patch"
} | sha256sum)
if [[ ! -f "$prefix/recipe" || "$(cat "$prefix/recipe")" != "$recipe" ]]; then
    fetch protobuf-all-21.12.tar.gz 2c6a36c7b5a55accae063667ef3c55f2642e67476d96d355ff0acb13dbb47f09 \
        https://github.com/protocolbuffers/protobuf/releases/download/v21.12/protobuf-all-21.12.tar.gz
    fetch openssl-3.5.10.tar.gz 809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03 \
        https://github.com/openssl/openssl/releases/download/openssl-3.5.10/openssl-3.5.10.tar.gz
    fetch opus-1.6.1.tar.gz 6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1 \
        https://ftp.osuosl.org/pub/xiph/releases/opus/opus-1.6.1.tar.gz
    fetch boost-1.92.0-b2-nodocs.tar.xz ea7b982002cc9dfbe59b0b217b206f470dc75f3de0bb2973d844118934d82411 \
        https://github.com/boostorg/boost/releases/download/boost-1.92.0/boost-1.92.0-b2-nodocs.tar.xz
    extract protobuf protobuf-all-21.12.tar.gz
    install_package protobuf -Dprotobuf_BUILD_TESTS=OFF -Dprotobuf_WITH_ZLIB=OFF \
        -Dprotobuf_BUILD_SHARED_LIBS=OFF -Dprotobuf_BUILD_PROTOC_BINARIES=ON
    extract opus opus-1.6.1.tar.gz
    patch -f -F0 -d "$work/opus" -p1 < "$repo/native/cmake/opus/opus-neon.patch"
    install_package opus -DOPUS_BUILD_SHARED_LIBRARY=OFF -DOPUS_BUILD_TESTING=OFF -DOPUS_BUILD_PROGRAMS=OFF

    json=9cca280a4d0ccf0c08f47a99aa71d1b0e52f8d03
    rm -rf -- "$work/json"
    git init -q "$work/json"
    git -C "$work/json" fetch -q --depth 1 https://github.com/nlohmann/json.git "$json"
    git -C "$work/json" checkout -q --detach "$json"
    install_package json -DJSON_BuildTests=OFF -DJSON_Install=ON

    extract openssl openssl-3.5.10.tar.gz
    rm -rf -- "$work/build-openssl"
    mkdir "$work/build-openssl"
    (
        # OneCore avoids linking the restricted network worker to USER32
        # through OpenSSL's fatal error dialog.
        # The makefile uses relative paths and settings that must stay as they are.
        export MSYS2_ARG_CONV_EXCL='*'
        cd "$work/build-openssl"
        perl ../openssl/Configure mingw64 --cross-compile-prefix="$target-" \
            -DOPENSSL_SYS_WIN_CORE no-shared no-tests no-apps no-module no-autoload-config \
            --prefix='C:/Program Files/DesktopArc' --openssldir=ssl
        make -j"$jobs" build_libs
    ) > "$prefix/openssl.log" 2>&1 || { tail -25 "$prefix/openssl.log"; exit 1; }
    cp -R "$work/openssl/include/openssl" "$prefix/include/"
    cp "$work/build-openssl/include/openssl/"*.h "$prefix/include/openssl/"
    cp "$work/build-openssl/"{libcrypto,libssl}.a "$prefix/lib/"

    # Only the headers of Boost are used. The archive has them in one directory.
    extract boost boost-1.92.0-b2-nodocs.tar.xz
    cp -R "$work/boost/boost" "$prefix/include/"
    test -f "$prefix/include/boost/beast.hpp"
    echo "$recipe" > "$prefix/recipe"
fi
# End of library recipe
"$prefix/bin/protoc.exe" --version | tr -d '\r' | grep -Fx 'libprotoc 3.21.12'

bash "$repo/native/tools/encode-headers.sh" "$cache/video"
bash "$repo/native/tools/toml.sh" "$cache/tomlplusplus-3.4.0"

# The interface of Cisco's OpenH264. Users install the library themselves.
openh264="$cache/openh264-2.7.0"
mkdir -p "$openh264/wels"
while read -r digest name; do
    fetch "openh264-2.7.0/wels/$name" "$digest" \
        "https://raw.githubusercontent.com/cisco/openh264/v2.7.0/codec/api/wels/$name"
done <<'END'
21f29b20c24f7c7946f2e243d0bc2532fb3542f6c28af338209477e70d9036c9 codec_api.h
a40581a24263866dca19911928f7bc4eb354ff78d9dd56dbf0f55fc4fd923726 codec_app_def.h
f974d269b5935e8dc7265b8bfc02f60e5185b4d6165d30541d2758a4506f1979 codec_def.h
7064ce53c15b1ed4295740a01293865c3306c23845562fe40bb11c1cea481f36 codec_ver.h
END

# A changed patch needs a fresh export of the transport library.
if [[ -d "$cache/deps" ]] && ! (cd "$repo/native" && cmake -E sha256sum cmake/*.patch tools/prepare.sh) |
        cmp -s - "$cache/deps/.inputs"; then
    rm -rf -- "${cache:?}/deps"
fi
if [[ ! -d "$cache/deps" ]]; then
    bash "$repo/native/tools/prepare.sh" "$cache/deps"
fi
if [[ ! -d "$cache/pugixml" ]]; then
    bash "$repo/native/tools/xml.sh" "$cache/pugixml"
fi

cmake -S "$repo/native" -B "$build" "${common[@]}" -DFETCHCONTENT_FULLY_DISCONNECTED=ON \
    -DBUILD_TESTING=ON -DARC_SERVICE_ONLY=OFF -DARC_BOOST_HEADERS="$prefix/include" \
    -DARC_RTC_SOURCE="$cache/deps" -DARC_XML_SOURCE="$cache/pugixml" \
    -DOPUS_LIBRARY="$prefix/lib/libopus.a" -DOPUS_INCLUDE_DIR="$prefix/include" \
    -DOPENSSL_INCLUDE_DIR="$prefix/include" -DSSL_EAY:FILEPATH="$prefix/lib/libssl.a" \
    -DLIB_EAY:FILEPATH="$prefix/lib/libcrypto.a" -DOPENSSL_USE_STATIC_LIBS=TRUE \
    -DARC_VIDEO_HEADERS="$cache/video" -DARC_OPENH264_HEADERS="$openh264" -DARC_TOML_HEADERS="$cache/tomlplusplus-3.4.0" \
    -DProtobuf_USE_STATIC_LIBS=TRUE -DProtobuf_PROTOC_EXECUTABLE="$prefix/bin/protoc.exe" \
    -DProtobuf_LIBRARY_RELEASE:FILEPATH="$prefix/lib/libprotobuf.a" \
    -DProtobuf_INCLUDE_DIR="$prefix/include" -Dnlohmann_json_DIR="$prefix/share/cmake/nlohmann_json"
cmake --build "$build" --parallel "$jobs"
ctest --test-dir "$build" -N
