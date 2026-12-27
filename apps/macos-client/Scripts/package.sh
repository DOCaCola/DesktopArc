#!/bin/bash
# SPDX-License-Identifier: MPL-2.0
# Produce a local universal archive, or package a Developer ID build for
# subsequent notarization. This step never uploads a bundle or publishes a feed.
set -euo pipefail
app="$(cd "$(dirname "$0")/.." && pwd)"
repo="$(cd "$app/../.." && pwd)"
deps="${ARC_APPLE_DEPS:-$repo/target/native-apple-deps}"
cache="${ARC_SOURCE_CACHE:-$repo/target/native-apple-sources}"
tools="${ARC_TOOL_DIR:-/opt/homebrew/bin}"
export PATH="$tools:/usr/bin:/bin:/usr/sbin:/sbin"
cd "$app"
version=${1:?marketing version}
build=${2:?build number}
[[ "$version" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ && "$build" =~ ^[1-9][0-9]*$ ]] || exit 2
if [[ -n "${ARC_PREFIX_ARM64:-}${ARC_PREFIX_X86_64:-}${ARC_PROTOC:-}" ]]; then
    echo "Packaging requires the pinned dependency tree." >&2
    exit 2
fi
identity=${ARC_SIGNING_IDENTITY:--}
options=("CODE_SIGN_IDENTITY=$identity")
if [[ "$identity" == '-' ]]; then
    # Ad hoc signatures have no team identity for library validation of Sparkle.
    options+=("ENABLE_HARDENED_RUNTIME=NO")
else
    : "${ARC_SOURCE_URL:?URL for the release source and dependency changes}"
    options+=("DEVELOPMENT_TEAM=${ARC_TEAM_ID:?signing team}" "OTHER_CODE_SIGN_FLAGS=--timestamp")
fi
if [[ -n "${UPDATE_FEED_URL:-}${UPDATE_PUBLIC_KEY:-}" ]]; then
    options+=("UPDATE_FEED_URL=${UPDATE_FEED_URL:?missing feed URL}" "UPDATE_PUBLIC_KEY=${UPDATE_PUBLIC_KEY:?missing public key}")
fi
bash Scripts/prepare-dependencies.sh
mkdir -p Build/Packages Build/Native
out=$(mktemp -d "$app/Build/Packages/$version-$build.XXXXXXXX")
echo "Package directory $out"
notice=Build/Native/Notices.txt
notice_for() {
    test -s "$2"
    printf '\n\n%s\n\n' "$1"
    cat "$2"
}
{
    echo "DesktopArc $version ($build)"
    echo "Source and changes to dependencies"
    echo "${ARC_SOURCE_URL:-https://github.com/DOCaCola/DesktopArc}"
    notice_for DesktopArc "$repo/LICENSE"
    notice_for libdatachannel "$cache/deps/LICENSE"
    notice_for libjuice "$cache/deps/deps/libjuice/LICENSE"
    notice_for libsrtp "$cache/deps/deps/libsrtp/LICENSE"
    notice_for plog "$cache/deps/deps/plog/LICENSE"
    notice_for usrsctp "$cache/deps/deps/usrsctp/LICENSE.md"
    notice_for pugixml "$cache/pugixml/LICENSE.md"
    for file in "$deps/licenses/"*.txt; do
        notice_for "$(basename "$file" .txt)" "$file"
    done
} >"$out/notices"
mv "$out/notices" "$notice"
xcodegen generate --spec package.yml
project=DesktopArc.xcodeproj
packages="$out/packages"
settings=(-project "$project" -scheme DesktopArc -configuration Release
    -clonedSourcePackagesDirPath "$packages" -derivedDataPath "$out/derived"
    -destination 'generic/platform=macOS')
xcodebuild "${settings[@]}" -resolvePackageDependencies >"$out/resolve.log" 2>&1
test "$(git -C "$packages/checkouts/Sparkle" rev-parse HEAD)" = ab7d71291238df6e0492143b120c9b696a35f603
(
    cd "$packages"
    echo "389a4e4e9a32f059775b13a06e25a591445ba229d2838d26dd3e7c0c45127cfe  checkouts/Sparkle/LICENSE" | shasum -a 256 -c -
)
notice_for Sparkle "$packages/checkouts/Sparkle/LICENSE" >>"$notice"
archive="$out/DesktopArc.xcarchive"
xcodebuild "${settings[@]}" -disableAutomaticPackageResolution -skipPackageUpdates \
    -archivePath "$archive" -jobs "${ARC_JOBS:-4}" ARCHS="arm64 x86_64" ONLY_ACTIVE_ARCH=NO DEBUG_INFORMATION_FORMAT=dwarf-with-dsym \
    MARKETING_VERSION="$version" CURRENT_PROJECT_VERSION="$build" \
    ARC_TOOL_DIR="$tools" ARC_SOURCE_CACHE="$cache" ARC_APPLE_DEPS="$deps" \
    "${options[@]}" archive >"$out/archive.log" 2>&1 || { tail -30 "$out/archive.log"; exit 1; }
bundle="$archive/Products/Applications/DesktopArc.app"
symbols="$archive/dSYMs/DesktopArc.app.dSYM"
name="DesktopArc-$version-$build"
ditto -c -k --keepParent "$bundle" "$out/$name.zip"
ditto -c -k --keepParent "$symbols" "$out/$name.dSYM.zip"
ditto -x -k "$out/$name.zip" "$out/extracted"
ditto -x -k "$out/$name.dSYM.zip" "$out/extracted"
copy="$out/extracted/DesktopArc.app"
binary="$copy/Contents/MacOS/DesktopArc"
plist="$copy/Contents/Info.plist"
cmp "$notice" "$copy/Contents/Resources/Notices.txt"
test -s "$copy/Contents/Resources/default.metallib"
test "$(plutil -extract CFBundleVersion raw "$plist")" = "$build"
test "$(plutil -extract CFBundleShortVersionString raw "$plist")" = "$version"
test "$(plutil -extract CFBundleIdentifier raw "$plist")" = org.desktoparc.client
test "$(plutil -extract SUFeedURL raw "$plist")" = "${UPDATE_FEED_URL:-}"
test "$(plutil -extract SUPublicEDKey raw "$plist")" = "${UPDATE_PUBLIC_KEY:-}"
codesign --verify --deep --strict --verbose=2 "$copy"
codesign -d --entitlements - --xml "$copy" >"$out/entitlements.plist"
/usr/libexec/PlistBuddy -c 'Print :com.apple.security.device.audio-input' "$out/entitlements.plist" | grep -qx true
if [[ "$identity" != '-' ]]; then
    codesign -dv --verbose=4 "$copy" 2>"$out/signature.txt"
    grep -q '^Authority=Developer ID Application:' "$out/signature.txt"
    grep -Fxq "TeamIdentifier=$ARC_TEAM_ID" "$out/signature.txt"
fi
xcrun lipo "$binary" -verify_arch arm64 x86_64
xcrun lipo "$copy/Contents/Frameworks/Sparkle.framework/Sparkle" -verify_arch arm64 x86_64
xcrun lipo Build/Native/Release/libDesktopArcCore.a -verify_arch arm64 x86_64
xcrun dwarfdump --uuid "$binary" | awk '{print $2,$3}' | sort >"$out/uuids"
xcrun dwarfdump --uuid "$out/extracted/DesktopArc.app.dSYM" | awk '{print $2,$3}' | sort >"$out/symbol-uuids"
test "$(wc -l <"$out/uuids")" -eq 2
cmp "$out/uuids" "$out/symbol-uuids"
for arch in arm64 x86_64; do
    xcrun dwarfdump --arch "$arch" --debug-line "$out/extracted/DesktopArc.app.dSYM" |
        awk '/stream_session.cpp/ { native = 1 } /DesktopArcApp.swift/ { app = 1 } END { exit !(native && app) }'
done
xcrun otool -arch all -L "$binary" >"$out/linkage"
xcrun nm -arch all -a "$binary" >"$out/symbols"
if grep -Ei 'uniffi|rust_eh_personality|__rust_(alloc|dealloc)|__rustc' "$out/symbols"; then exit 1; fi
if grep -Ei '(^|[ /])(rustc|cargo|rustup|uniffi-bindgen)( |$)|Build/Core|arc_clientFFI' "$out/archive.log" "$out/resolve.log"; then exit 1; fi
if grep -E '/opt/homebrew/|/usr/local/|lib(ssl|crypto|protobuf|opus|datachannel|juice|srtp|usrsctp)' "$out/linkage"; then exit 1; fi
cp "$deps/manifest.sha256" "$out/dependencies.sha256"
cp "$project/project.xcworkspace/xcshareddata/swiftpm/Package.resolved" "$out/"
(
    cd "$out"
    shasum -a 256 *.zip archive.log resolve.log uuids symbol-uuids entitlements.plist \
        linkage dependencies.sha256 Package.resolved >package.sha256
    shasum -a 256 -c package.sha256
)
echo "Verified universal package $out/$name.zip"
