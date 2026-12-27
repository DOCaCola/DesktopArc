#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0
# Export the exact upstream trees without the Git metadata or unused examples.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
dest="${1:?destination for libdatachannel sources}"
pin=a782fe7d2863baa2c1221801e61476c6c2e4f6cf
mkdir -p "$(dirname "$dest")"
stage="$(mktemp -d)"
trap 'rm -rf -- "$stage"' EXIT
mkdir -p "$stage/src"
git init -q "$stage/upstream"
git -C "$stage/upstream" fetch --quiet --depth=1 https://github.com/paullouisageneau/libdatachannel.git "$pin"
git -C "$stage/upstream" checkout --quiet --detach "$pin"
git -C "$stage/upstream" submodule update --init --depth 1 deps/{libjuice,plog,libsrtp,usrsctp}
git -C "$stage/upstream" archive HEAD CMakeLists.txt cmake include src LICENSE | tar -xf - -C "$stage/src"
for lib in libjuice plog libsrtp usrsctp; do
    mkdir -p "$stage/src/deps/$lib"
    git -C "$stage/upstream/deps/$lib" archive HEAD | tar -xf - -C "$stage/src/deps/$lib"
done
git -C "$stage/upstream" submodule status
patch -d "$stage/src" -p1 < "$root/cmake/policy.patch"
patch -d "$stage/src/deps/libjuice" -p1 < "$root/cmake/relay-only.patch"
patch -d "$stage/src" -p1 < "$root/cmake/numeric-ice.patch"
patch -d "$stage/src" -p1 < "$root/cmake/host-candidates.patch"
patch -d "$stage/src" -p1 < "$root/cmake/windows-cxx.patch"
patch -f -F0 -d "$stage/src/deps/usrsctp" -p1 < "$root/cmake/sctp-message-end.patch"
patch -f -F0 -d "$stage/src/deps/usrsctp" -p1 < "$root/cmake/sctp-send-timer.patch"
patch -f -F0 -d "$stage/src" -p1 < "$root/cmake/paced-udp.patch"
patch -f -F0 -d "$stage/src" -p1 < "$root/cmake/sctp-window.patch"
patch -f -F0 -d "$stage/src" -p1 < "$root/cmake/sctp-priority.patch"
patch -f -F0 -d "$stage/src" -p1 < "$root/cmake/receive-path.patch"
patch -f -F0 -d "$stage/src" -p1 < "$root/cmake/ice-consent.patch"
patch -f -F0 -d "$stage/src" -p1 < "$root/cmake/ice-nomination.patch"
(cd "$root" && cmake -E sha256sum cmake/*.patch tools/prepare.sh) > "$stage/src/.inputs"
test ! -e "$dest"
mv "$stage/src" "$dest"
