#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
#
# Builds the Rust client core, crates/core/arc-client, into
# Build/Core/ArcClient.xcframework and generates its Swift bindings with
# UniFFI. Xcode runs this script before it compiles the app, and it also runs
# on its own from any directory.
#
# Architectures come from ARCHS when Xcode runs the script, and default to a
# universal build. CONFIGURATION=Release builds the core with Cargo's release
# profile.

set -eu

client_dir="$(cd "$(dirname "$0")/.." && pwd)"
repo_dir="$(cd "$client_dir/../.." && pwd)"
core_dir="$client_dir/Build/Core"
headers_dir="$core_dir/Headers"
bindings_dir="$core_dir/Bindings"

# Xcode runs build phases with a minimal PATH.
export PATH="$HOME/.cargo/bin:$PATH"
export MACOSX_DEPLOYMENT_TARGET=15.0

if [ "${CONFIGURATION:-Debug}" = "Release" ]; then
    cargo_profile=release
    profile_dir=release
else
    cargo_profile=dev
    profile_dir=debug
fi

static_libraries=""
for arch in ${ARCHS:-arm64 x86_64}; do
    case "$arch" in
        arm64) target=aarch64-apple-darwin ;;
        x86_64) target=x86_64-apple-darwin ;;
        *) echo "error: unsupported architecture $arch" >&2; exit 1 ;;
    esac
    cargo build --manifest-path "$repo_dir/Cargo.toml" -p arc-client --lib \
        --profile "$cargo_profile" --target "$target"
    static_libraries="$static_libraries $repo_dir/target/$target/$profile_dir/libarc_client.a"
    bindings_library="$repo_dir/target/$target/$profile_dir/libarc_client.dylib"
done

rm -rf "$core_dir"
mkdir -p "$headers_dir" "$bindings_dir"

# shellcheck disable=SC2086 # one argument per library
lipo -create $static_libraries -output "$core_dir/libarc_client.a"

cargo run --manifest-path "$repo_dir/Cargo.toml" -p arc-client --bin uniffi-bindgen -- \
    generate --library "$bindings_library" --language swift --out-dir "$bindings_dir"

cp "$bindings_dir/arc_clientFFI.h" "$headers_dir/"
cp "$repo_dir/crates/core/arc-client/include/arc_client_media.h" "$headers_dir/"
cat > "$headers_dir/module.modulemap" <<'MODULEMAP'
module arc_clientFFI {
    header "arc_clientFFI.h"
    header "arc_client_media.h"
    export *
}
MODULEMAP

xcodebuild -create-xcframework \
    -library "$core_dir/libarc_client.a" -headers "$headers_dir" \
    -output "$core_dir/ArcClient.xcframework" >/dev/null
