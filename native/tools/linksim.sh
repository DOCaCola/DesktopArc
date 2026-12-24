#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0
# bash native/tools/linksim.sh build
# bash native/tools/linksim.sh profiles
# bash native/tools/linksim.sh run PROFILE [SCENE [SEED]]
# bash native/tools/linksim.sh all [SCENE [SEED]]
# bash native/tools/linksim.sh compare SCENE "PROFILES" "SEEDS" NAME=/absolute/binary ...
# bash native/tools/linksim.sh summarize FOLDER ...
set -euo pipefail
repo="$(cd "$(dirname "$0")/../.." && pwd)"
out="${ARC_BUILD:-$repo/target/native-linux}"
work="${LINKSIM_WORK:-$out/linksim}"
results="${LINKSIM_RESULTS:-$work/results}"
traces="$work/traces"
built_binary="$out/release/arc-linksim"
source "$repo/native/tools/profiles.sh"
source "$repo/native/tools/run_profile.sh"

summarize() {
    local mounts=() folders=() folder name i=0
    for folder in "$@"; do
        folder="$(cd "$folder" && pwd)"
        name="$(basename "$folder")"
        mounts+=(-v "$folder:/summaries/$i/$name:ro")
        folders+=("/summaries/$i/$name")
        i=$((i+1))
    done
    docker run --rm --network=none -v "$built_binary:/usr/local/bin/arc-linksim:ro" \
        "${mounts[@]}" "$image" arc-linksim summarize "${folders[@]}"
}

# Interleave variants per seed. A failed lane fails the overall comparison.
compare() {
    local scene="$1" profile_names="$2" seeds="$3"
    shift 3
    local jobs="${LINKSIM_JOBS:-1}" base="$results" lane variant folders=() workers=()
    local name i seed profile failed=0
    [[ "$jobs" =~ ^[1-9][0-9]*$ && $# -gt 0 ]] || return 1
    for variant in "$@"; do
        name="${variant%%=*}"
        [[ "$name" =~ ^[a-zA-Z0-9_-]+$ && "$variant" == *=/* && -x "${variant#*=}" ]] || return 1
        folders+=("$base/$name")
    done
    for ((lane=0;lane<jobs;lane++)); do
        (
            i=0
            for seed in $seeds; do
                if ((i++ % jobs == lane)); then
                    for profile in $profile_names; do
                        for variant in "$@"; do
                            results="$base/${variant%%=*}" LINKSIM_BINARY="${variant#*=}" \
                                run_profile "$profile" "$scene" "$seed" >/dev/null
                        done
                    done
                fi
            done
        ) &
        workers+=("$!")
    done
    for worker in "${workers[@]}"; do wait "$worker" || failed=1; done
    ((failed==0)) || return 1
    summarize "${folders[@]}"
}

command="${1:-}"
if [[ "$command" != all || "${2:-standard}" == standard ]]; then
    profiles+=("${standard_profiles[@]}")
fi
case "$command" in
    build) exec bash "$repo/native/tools/linux.sh" release ;;
    profiles) printf '%s\n' "${profiles[@]}" | cut -d'|' -f1; exit ;;
    run|all|compare|summarize) shift ;;
    *) sed -n '3,8p' "$0" >&2; exit 2 ;;
esac
image=$(cat "$out/image.id")
if [[ "$command" == summarize ]]; then summarize "$@"; exit; fi
network=$(docker network create --internal "arc-links-$$")
trap 'docker network rm "$network" >/dev/null' EXIT
case "$command" in
    run) run_profile "$@" ;;
    all) for line in "${profiles[@]}"; do run_profile "${line%%|*}" "$@"; done ;;
    compare) compare "$@" ;;
esac
