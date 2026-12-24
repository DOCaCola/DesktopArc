#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0
set -euo pipefail
dest="${1:?destination for pugixml}"
pin=c8033ce9d039e7f9d134877c363397b3cfe20816
test ! -e "$dest"
work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
mkdir -p "$work/export" "$(dirname "$dest")"
git init -q "$work/upstream"
git -C "$work/upstream" fetch --quiet --depth=1 https://github.com/zeux/pugixml.git "$pin"
git -C "$work/upstream" archive "$pin" src LICENSE.md | tar -xf - -C "$work/export"
(cd "$work/export" && cmake -E sha256sum src/* LICENSE.md > .inputs)
mv "$work/export" "$dest"
echo "Exported pugixml $pin"
