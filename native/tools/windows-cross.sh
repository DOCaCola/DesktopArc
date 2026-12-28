#!/bin/bash
# SPDX-License-Identifier: MPL-2.0
# Cross-compile the Windows host libraries and test binaries on a Mac.
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
cache="${ARC_SOURCE_CACHE:-$repo/target/native-apple-sources}"
host="${ARC_APPLE_DEPS:-$repo/target/native-apple-deps}"
out="${ARC_WINDOWS_BUILD:-$repo/target/native-windows}"
jobs="${ARC_JOBS:-4}"
export PATH="${ARC_TOOL_DIR:-/opt/homebrew/bin}:/usr/bin:/bin:/usr/sbin:/sbin"
cd "$repo"
bash apps/macos-client/Scripts/prepare-dependencies.sh
protoc="$host/$(uname -m)/bin/protoc"
"$protoc" --version | grep -Fx 'libprotoc 3.21.12'
mkdir -p "$out"
work=$(mktemp -d /tmp/desktoparc-windows.XXXXXXXX)
trap 'rm -rf -- "$work"' EXIT
sdk=llvm-mingw-20261215-ucrt-macos-universal
archive="$cache/$sdk.tar.xz"
digest=b4351e7d29b9b0a706802a29e9006b0c617e06608d8d781d521d463c783bf46c
if [[ ! -f "$archive" ]]; then
    curl --fail --location --proto '=https' --retry 3 \
        "https://github.com/mstorsjo/llvm-mingw/releases/download/20261215/$sdk.tar.xz" -o "$work/sdk.tar.xz"
    (cd "$work" && echo "$digest  sdk.tar.xz" | shasum -c -)
    mv "$work/sdk.tar.xz" "$archive"
fi
(cd "$cache" && echo "$digest  $sdk.tar.xz" | shasum -c -)
if [[ ! -d "$out/$sdk" ]]; then
    tar -xf "$archive" -C "$work"
    mv "$work/$sdk" "$out/"
fi
export PATH="$out/$sdk/bin:$PATH"

bash "$repo/native/tools/encode-headers.sh" "$cache/video"
bash "$repo/native/tools/toml.sh" "$cache/tomlplusplus-3.4.0"

# The interface of Cisco's OpenH264. Users install the library themselves.
openh264="$cache/openh264-2.7.0"
check_openh264() {
    (cd "$1/wels" && shasum -c -) <<'END'
21f29b20c24f7c7946f2e243d0bc2532fb3542f6c28af338209477e70d9036c9  codec_api.h
a40581a24263866dca19911928f7bc4eb354ff78d9dd56dbf0f55fc4fd923726  codec_app_def.h
f974d269b5935e8dc7265b8bfc02f60e5185b4d6165d30541d2758a4506f1979  codec_def.h
7064ce53c15b1ed4295740a01293865c3306c23845562fe40bb11c1cea481f36  codec_ver.h
END
}
if [[ ! -d "$openh264" ]]; then
    mkdir -p "$work/openh264/wels"
    for name in codec_api.h codec_app_def.h codec_def.h codec_ver.h; do
        curl --fail --location --proto '=https' --retry 3 \
            "https://raw.githubusercontent.com/cisco/openh264/v2.7.0/codec/api/wels/$name" \
            -o "$work/openh264/wels/$name"
    done
    check_openh264 "$work/openh264"
    mv "$work/openh264" "$openh264"
fi
check_openh264 "$openh264"

# Keep the makefile builds in a path without spaces. The installed libraries,
# generated headers, build logs and test binaries remain in the output tree.
extract() {
    local package=$1 file=$2 hash=$3
    (cd "$cache" && echo "$hash  $file" | shasum -c -)
    mkdir "$work/$package"
    tar -xf "$cache/$file" --strip-components=1 -C "$work/$package"
}
extract protobuf protobuf-all-21.12.tar.gz 2c6a36c7b5a55accae063667ef3c55f2642e67476d96d355ff0acb13dbb47f09
extract openssl openssl-3.5.10.tar.gz 809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03
extract opus opus-1.6.1.tar.gz 6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1
patch -f -F0 -d "$work/opus" -p1 < native/cmake/opus/opus-neon.patch
for arch in x86_64 aarch64; do
    target="$arch-w64-mingw32"
    prefix="$out/$arch"
    build="$out/build-$arch"
    mkdir -p "$prefix/lib" "$prefix/include" "$work/ssl-$arch"
    "$target-clang++" --version
    common=(-G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_SYSTEM_NAME=Windows -DCMAKE_SYSTEM_PROCESSOR="$arch"
            -DCMAKE_C_COMPILER="$target-clang" -DCMAKE_CXX_COMPILER="$target-clang++"
            -DCMAKE_RC_COMPILER="$target-windres" -DCMAKE_EXE_LINKER_FLAGS=-static
            -DCMAKE_POLICY_VERSION_MINIMUM=3.10 -DCMAKE_INSTALL_PREFIX="$prefix")
    (
        trap 'tail -25 "$prefix/openssl.log" >&3' ERR
        cd "$work/ssl-$arch"
        perl ../openssl/Configure mingw64 --cross-compile-prefix="$target-" \
            no-asm no-shared no-tests no-apps no-module no-autoload-config \
            --prefix='C:/Program Files/DesktopArc' --openssldir=ssl
        make -j"$jobs" build_libs
        cp -R ../openssl/include/openssl "$prefix/include/"
        cp include/openssl/*.h "$prefix/include/openssl/"
        cp libcrypto.a libssl.a "$prefix/lib/"
    ) 3>&2 > "$prefix/openssl.log" 2>&1
    cmake -S "$work/protobuf" -B "$work/proto-$arch" "${common[@]}" \
        -Dprotobuf_BUILD_TESTS=OFF -Dprotobuf_BUILD_PROTOC_BINARIES=OFF \
        -Dprotobuf_BUILD_LIBPROTOC=OFF -Dprotobuf_WITH_ZLIB=OFF -Dprotobuf_BUILD_SHARED_LIBS=OFF
    cmake -S "$work/opus" -B "$work/opus-$arch" "${common[@]}" \
        -DOPUS_BUILD_SHARED_LIBRARY=OFF -DOPUS_BUILD_TESTING=OFF -DOPUS_BUILD_PROGRAMS=OFF
    for lib in proto opus; do
        directory="$work/$lib-$arch"
        ninja -C "$directory" -t commands > "$prefix/$lib.commands"
        cmake --build "$directory" --parallel "$jobs"
        cmake --install "$directory"
    done
    cmake -S native -B "$build" "${common[@]}" -DFETCHCONTENT_FULLY_DISCONNECTED=ON \
        -DBUILD_TESTING=ON -DARC_SERVICE_ONLY=OFF -DARC_BOOST_HEADERS="$host/common/include" \
        -DARC_RTC_SOURCE="$cache/deps" -DARC_XML_SOURCE="$cache/pugixml" \
        -DOPUS_LIBRARY="$prefix/lib/libopus.a" -DOPUS_INCLUDE_DIR="$prefix/include" \
        -DOPENSSL_INCLUDE_DIR="$prefix/include" -DSSL_EAY:FILEPATH="$prefix/lib/libssl.a" \
        -DLIB_EAY:FILEPATH="$prefix/lib/libcrypto.a" -DOPENSSL_USE_STATIC_LIBS=TRUE \
        -DARC_VIDEO_HEADERS="$cache/video" -DARC_OPENH264_HEADERS="$openh264" -DARC_TOML_HEADERS="$cache/tomlplusplus-3.4.0" \
        -DProtobuf_PROTOC_EXECUTABLE="$protoc" -DProtobuf_LIBRARY_RELEASE:FILEPATH="$prefix/lib/libprotobuf.a" \
        -DProtobuf_INCLUDE_DIR="$prefix/include" -Dnlohmann_json_DIR="$host/common/share/cmake/nlohmann_json"
    ninja -C "$build" -t commands > "$prefix/native.commands"
    cmake --build "$build" --parallel "$jobs"
    ctest --test-dir "$build" -N | tee "$prefix/tests.txt"
    case "$arch" in
        x86_64) machine=IMAGE_FILE_MACHINE_AMD64 ;;
        aarch64) machine=IMAGE_FILE_MACHINE_ARM64 ;;
    esac
    find "$build" -type f \( -name '*.exe' -o -name '*.dll' \) ! -path '*/CMakeFiles/*' > "$prefix/products.txt"
    grep -q '/relay-stream-test.exe$' "$prefix/products.txt"
    grep -q '/arc_credprov.dll$' "$prefix/products.txt"
    while IFS= read -r exe; do
        file "$exe"
        llvm-readobj --file-headers "$exe" | grep -F "$machine"
        llvm-readobj --coff-imports "$exe" | grep 'Name:'
    done < "$prefix/products.txt" > "$prefix/imports.txt"
    # CTest rewrites its temporary log even when only listing tests.
    # Record installed inputs, build commands and actual products.
    (
        cd "$out"
        {
            find "$arch" -type f -print0
            find "build-$arch" -type f ! -path '*/CMakeFiles/*' \
                \( -name '*.a' -o -name '*.exe' -o -name '*.dll' \) -print0
        } | xargs -0 shasum -a 256 > "$arch.sha256"
    )
done
