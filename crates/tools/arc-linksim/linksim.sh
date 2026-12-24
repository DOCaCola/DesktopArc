#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0
# Runs arc-linksim over emulated network links in a Linux container.
#
#   linksim.sh build                       builds the image and the binary
#   linksim.sh run PROFILE [SCENE] [SEED]  runs one profile
#   linksim.sh all [SCENE] [SEED]          runs every profile
#   linksim.sh compare SCENE "PROFILES" "SEEDS" NAME=BINARY...
#                                          runs every profile and seed with
#                                          each binary and prints the summary
#   linksim.sh summarize FOLDER...         prints the means over the runs in
#                                          result folders
#   linksim.sh profiles                    lists the profiles
#
# The sender runs in the container's own network namespace and the receiver
# inside Mahimahi's shells, so media crosses the emulated downlink and the
# feedback crosses the uplink. Results go to $LINKSIM_RESULTS, and those of
# compare to a folder per binary name in it.
#
# LINKSIM_IMAGE selects the test image. LINKSIM_SENDER and LINKSIM_RECEIVER
# independently select executables for mixed-version runs.
# LINKSIM_STR0M names a local checkout of str0m that the build uses in place
# of the pinned revision, for trying changes to it before they are pushed.
# LINKSIM_BINARY runs a saved binary in place of the last build, for
# comparing builds side by side. LINKSIM_JOBS runs compare in that many
# lanes at once, each with its own seeds. Every lane takes CPU from the
# others, so more than two lanes change the results on a laptop.
#
# The seed fixes the frame sizes of the encoder model and the traces of
# jitter links. Mahimahi draws random loss and outages without a seed, so
# profiles with a loss or on/off column differ between runs with one seed.
# Compare means over several seeds. The encoder model stands for the host's
# encoders with frame sizes measured in real sessions, and the receiver
# models the client's loss handling without decoding.

set -euo pipefail

tool_dir="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$tool_dir/../../.." && pwd)"
image="${LINKSIM_IMAGE:-arc-linksim}"
work="${LINKSIM_WORK:-/tmp/arc-linksim}"
results="${LINKSIM_RESULTS:-$work/results}"
traces="$work/traces"
built_binary="$repo/target/linux/release/arc-linksim"
source "$repo/native/tools/profiles.sh"

build() {
  docker build -q -t "$image" -f "$tool_dir/Dockerfile" "$tool_dir" > /dev/null
  local str0m=()
  if [[ -n "${LINKSIM_STR0M:-}" ]]; then
    str0m=(-v "$LINKSIM_STR0M:/str0m:ro")
    # The path patch rewrites str0m's entries in the lock file.
    cp "$repo/Cargo.lock" "$work/Cargo.lock.pinned"
  fi
  docker run --rm -v "$repo:/src" -v arc-linksim-registry:/root/.cargo/registry -v arc-linksim-git:/root/.cargo/git \
    -v arc-linksim-rustup:/root/.rustup -e CARGO_TARGET_DIR=/src/target/linux ${str0m[@]+"${str0m[@]}"} -w /src "$image" \
    cargo build --release -q -p arc-linksim ${LINKSIM_STR0M:+--config "patch.crates-io.str0m.path='/str0m'"}
  if [[ -n "${LINKSIM_STR0M:-}" ]]; then
    mv "$work/Cargo.lock.pinned" "$repo/Cargo.lock"
  fi
}

run_profile() {
  local name="$1" scene="${2:-standard}" seed="${3:-1}"
  IFS='|' read -r _ delay down up queue down_loss up_loss onoff cross power_save <<< "$(profile_line "$name")"
  [[ "$seed" =~ ^[0-9]+$ && "$scene" =~ ^[a-zA-Z0-9_-]+$ ]] || return 1
  mkdir -p "$traces" "$results"
  case "$down" in *-driving|*-short) fetch_traces ;; esac
  local down_trace up_trace
  down_trace="$(trace_file "$down" down "$seed")"
  up_trace="$(trace_file "$up" up "$seed")"
  local chain=()
  [[ "$delay" != 0 ]] && chain+=(mm-delay "$delay")
  [[ "$down_loss" != 0 ]] && chain+=(mm-loss downlink "$down_loss")
  [[ "$up_loss" != 0 ]] && chain+=(mm-loss uplink "$up_loss")
  [[ -n "$onoff" ]] && chain+=(mm-onoff downlink "${onoff%,*}" "${onoff#*,}")
  chain+=(mm-link "/traces/$up_trace" "/traces/$down_trace")
  [[ "$queue" != infinite ]] && chain+=(--downlink-queue=droptail "--downlink-queue-args=bytes=$queue")
  local run="$name-$scene-$seed"
  local binary="${LINKSIM_BINARY:-$built_binary}"
  local sender="${LINKSIM_SENDER:-$binary}" receiver="${LINKSIM_RECEIVER:-$binary}"
  [[ -x "$sender" && -x "$receiver" ]] || { echo "missing endpoint executable" >&2; return 1; }
  local network=()
  if [[ -n "${LINKSIM_NETWORK:-}" ]]; then network=(--network "$LINKSIM_NETWORK"); fi
  chain+=("--downlink-log=/results/$run.downlink.log" "--uplink-log=/results/$run.uplink.log")
  # The TCP download's server runs next to the sender, and its client next
  # to the receiver, until the receiver is done.
  local cross_server="" cross_start="" cross_stop=""
  if [[ "$cross" == tcp ]]; then
    cross_server="iperf3 --server --daemon --logfile /results/$run.cross-server.log"
    cross_start="iperf3 --client \$address --reverse --time 600 > /results/$run.cross.log 2>&1 & cross=\\\$!;"
    cross_stop="kill \\\$cross;"
  fi
  # The power save stage takes the sender's UDP packets on their way into
  # the emulated link. Packets pass unheld until the stage has bound.
  local power_save_start=""
  if [[ -n "$power_save" ]]; then
    power_save_start="iptables -A OUTPUT -p udp -j NFQUEUE --queue-num 0 --queue-bypass
      arc-linksim powersave --sleep-ms ${power_save%,*} --beacon-ms ${power_save#*,} > /results/$run.powersave.log 2>&1 &"
  fi
  docker run --rm --privileged ${network[@]+"${network[@]}"} -v "$sender:/usr/local/bin/arc-linksim:ro" -v "$receiver:/usr/local/bin/arc-receiver:ro" -v "$traces:/traces:ro" -v "$results:/results" \
    -e ARC_LINKSIM_LOG="${ARC_LINKSIM_LOG:-info,str0m::bwe=debug}" "$image" bash -c "
      set -e
      sysctl -q -w net.ipv4.ip_forward=1
      sysctl -q -w net.core.rmem_max=8388608 net.core.wmem_max=8388608
      chmod 777 /results
      address=\$(hostname -I | awk '{print \$1}')
      grep Udp: /proc/net/snmp > /results/$run.udp-send.before
      $cross_server
      $power_save_start
      timeout 130 arc-linksim send --listen 0.0.0.0:7000 --scene $scene --seed $seed > /results/$run.send.log 2>&1 &
      sender=\$!
      timeout 125 runuser -u linksim -- ${chain[*]} -- sh -ec \"$cross_start grep Udp: /proc/net/snmp > /results/$run.udp-receive.before; arc-receiver receive --connect \$address:7000 --profile $name --out /results/$run.json 2> /results/$run.receive.log; $cross_stop grep Udp: /proc/net/snmp > /results/$run.udp-receive.after; cat /proc/net/dev > /results/$run.dev-receive.after\"
      wait \$sender
      test -s /results/$run.json
      grep Udp: /proc/net/snmp > /results/$run.udp-send.after
      cat /proc/net/dev > /results/$run.dev-send.after
    "
}

summarize() {
  local mounts=() folders=() folder name
  for folder in "$@"; do
    folder="$(cd "$folder" && pwd)"
    name="$(basename "$folder")"
    mounts+=(-v "$folder:/summary/$name:ro")
    folders+=("/summary/$name")
  done
  docker run --rm -v "$built_binary:/usr/local/bin/arc-linksim:ro" "${mounts[@]}" "$image" arc-linksim summarize "${folders[@]}"
}

# Each lane runs its seeds in turn, and for every seed and profile each
# binary right after the other, so a change in the machine's load falls on
# all binaries alike.
compare() {
  local scene="$1" profile_names="$2" seeds="$3"
  shift 3
  local jobs="${LINKSIM_JOBS:-1}" base="$results" lane variant folders=()
  fetch_traces
  for variant in "$@"; do
    folders+=("$base/${variant%%=*}")
  done
  for ((lane = 0; lane < jobs; lane++)); do
    (
      index=0
      for seed in $seeds; do
        if ((index++ % jobs == lane)); then
          for profile in $profile_names; do
            for variant in "$@"; do
              results="$base/${variant%%=*}" LINKSIM_BINARY="${variant#*=}" run_profile "$profile" "$scene" "$seed" > /dev/null 2>&1 \
                || echo "${variant%%=*} $profile $seed failed" >&2
            done
          done
        fi
      done
    ) &
  done
  wait
  summarize "${folders[@]}"
}

case "${1:-}" in
  build) build ;;
  run) shift; run_profile "$@" ;;
  all)
    shift
    for line in "${profiles[@]}"; do
      name="${line%%|*}"
      echo "== $name"
      run_profile "$name" "$@" || echo "$name failed"
    done
    ;;
  compare) shift; compare "$@" ;;
  summarize) shift; summarize "$@" ;;
  profiles) printf '%s\n' "${profiles[@]}" | cut -d'|' -f1 ;;
  *) sed -n '2,31p' "$0"; exit 1 ;;
esac
