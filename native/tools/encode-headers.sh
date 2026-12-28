#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0
# Compile against the interfaces only. The GPU driver supplies each runtime.
set -euo pipefail
cache=$1
mkdir -p "$cache"
fetch() {
    local file=$1 url=$2 hash=$3 digest
    if [[ ! -f "$file" ]]; then
        curl --fail --location --proto '=https' --retry 3 "$url" -o "$file.part"
        mv "$file.part" "$file"
    fi
    digest=$(cmake -E sha256sum "$file")
    if [[ ${digest%% *} != "$hash" ]]; then
        echo "Unexpected digest for $file" >&2
        exit 1
    fi
}
fetch "$cache/nvEncodeAPI-12.1.h" \
    https://raw.githubusercontent.com/FFmpeg/nv-codec-headers/n12.1.14.0/include/ffnvcodec/nvEncodeAPI.h \
    dbdaa8bcbc2b9325bd24bc68b36170a8432411518040e8d4c8421608cf217425
fetch "$cache/libvpl-2.17.0.tar.gz" \
    https://codeload.github.com/intel/libvpl/tar.gz/refs/tags/v2.17.0 \
    4de3e2faf1e8307fb282e4a43f443191810f6a6b0a484fffa7995ba1c814c6ec
(cd "$cache" && tar -xzf libvpl-2.17.0.tar.gz libvpl-2.17.0/api/vpl)
