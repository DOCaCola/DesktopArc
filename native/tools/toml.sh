#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0
# The same toml++ version as the broker, as an amalgamated header.
set -euo pipefail
header=$1/toml++/toml.hpp
mkdir -p "$1/toml++"
if [[ ! -f "$header" ]]; then
    curl --fail --location --proto '=https' --retry 3 "https://raw.githubusercontent.com/marzer/tomlplusplus/v3.4.0/toml.hpp" -o "$header.part"
    mv "$header.part" "$header"
fi
digest=$(cmake -E sha256sum "$header")
if [[ ${digest%% *} != 6b5172ad4dd6519aec67b919181fa7a38a2234131e5b2afa232dfe444819783e ]]; then
    echo "Unexpected toml++ header digest" >&2
    exit 1
fi
