#!/usr/bin/env bash
# Runs arc-linksim over emulated network links in a Linux container.
#
#   linksim.sh build                     builds the image and the binary
#   linksim.sh run PROFILE [SCENE] [SEED] runs one profile
#   linksim.sh all [SCENE] [SEED]        runs every profile
#   linksim.sh profiles                  lists the profiles
#
# The sender runs in the container's own network namespace and the receiver
# inside Mahimahi's shells, so media crosses the emulated downlink and the
# feedback crosses the uplink. Results go to $LINKSIM_RESULTS.
#
# LINKSIM_STR0M names a local checkout of str0m that the build uses in place
# of the pinned revision, for trying changes to it before they are pushed.
# LINKSIM_BINARY runs a saved binary in place of the last build, for
# comparing builds side by side.

set -euo pipefail

tool_dir="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$tool_dir/../../.." && pwd)"
image=arc-linksim
work="${LINKSIM_WORK:-/tmp/arc-linksim}"
results="${LINKSIM_RESULTS:-$work/results}"
traces="$work/traces"
recorded_traces=(ATT-LTE-driving TMobile-LTE-driving TMobile-UMTS-driving Verizon-LTE-driving Verizon-LTE-short)

# name|one-way delay ms|downlink|uplink|downlink queue|downlink loss|uplink loss|on/off
# Links are a rate in Mbps or a recorded trace. The queue is drop-tail in
# bytes, or "infinite". The on/off column takes mean on and off times in
# seconds for random outages of the downlink.
profiles=(
  "lan|0|500|500|1000000|0|0|"
  "wifi|1|40|33|250000|0|0|"
  "wifi-ac|1|250|100|1500000|0|0|"
  "cable|2|6|1|60000|0.00017|0.0001|"
  "dsl|5|2|0.256|25000|0.0005|0.00039|"
  "lte|50|50|10|infinite|0|0|"
  "3g-good|90|0.85|0.42|infinite|0.00008|0.00014|"
  "very-bad|500|1|1|infinite|0.1|0.1|"
  "vpn-uplink|9|8|50|16000|0.005|0|"
  "vpn-lossy|9|8|50|16000|0.03|0|"
  "long-240|120|50|50|1500000|0|0|"
  "capacity-steps|10|steps|50|150000|0|0|"
  "outages|20|20|20|250000|0|0|10,0.5"
  "lte-verizon|20|Verizon-LTE-driving|Verizon-LTE-driving|infinite|0|0|"
  "lte-verizon-short|20|Verizon-LTE-short|Verizon-LTE-short|infinite|0|0|"
  "lte-tmobile|20|TMobile-LTE-driving|TMobile-LTE-driving|infinite|0|0|"
  "lte-att|20|ATT-LTE-driving|ATT-LTE-driving|infinite|0|0|"
  "umts-tmobile|20|TMobile-UMTS-driving|TMobile-UMTS-driving|infinite|0|0|"
)

profile_line() {
  local line
  for line in "${profiles[@]}"; do
    [[ "${line%%|*}" == "$1" ]] && { echo "$line"; return; }
  done
  echo "unknown profile $1" >&2
  exit 1
}

# A trace of a fixed rate: one line per 1500-byte delivery opportunity,
# over one second, which Mahimahi repeats.
fixed_trace() {
  awk -v rate="$1" 'BEGIN { for (ms = 1; ms <= 1000; ms++) { n = int(ms * rate / 12) - int((ms - 1) * rate / 12); for (i = 0; i < n; i++) print ms } }'
}

# 30 Mbps for 15 s, 5 Mbps for 10 s, 30 Mbps for 10 s, 2 Mbps for 5 s.
steps_trace() {
  awk 'BEGIN {
    split("15 10 10 5", lengths, " "); split("30 5 30 2", rates, " "); start = 0
    for (s = 1; s <= 4; s++) {
      for (ms = 1; ms <= lengths[s] * 1000; ms++) {
        n = int(ms * rates[s] / 12) - int((ms - 1) * rates[s] / 12)
        for (i = 0; i < n; i++) print start + ms
      }
      start += lengths[s] * 1000
    }
  }'
}

trace_file() {
  local link="$1" direction="$2"
  case "$link" in
    steps) steps_trace > "$traces/steps.$direction"; echo "steps.$direction" ;;
    [0-9]*) fixed_trace "$link" > "$traces/fixed-$link.$direction"; echo "fixed-$link.$direction" ;;
    *) echo "$link.$direction" ;;
  esac
}

fetch_traces() {
  mkdir -p "$traces"
  local name direction
  for name in "${recorded_traces[@]}"; do
    for direction in up down; do
      [[ -s "$traces/$name.$direction" ]] && continue
      curl -sSf -o "$traces/$name.$direction" "https://raw.githubusercontent.com/ravinet/mahimahi/master/traces/$name.$direction"
    done
  done
}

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
  IFS='|' read -r _ delay down up queue down_loss up_loss onoff <<< "$(profile_line "$name")"
  fetch_traces
  mkdir -p "$results"
  local down_trace up_trace
  down_trace="$(trace_file "$down" down)"
  up_trace="$(trace_file "$up" up)"
  local chain=()
  [[ "$delay" != 0 ]] && chain+=(mm-delay "$delay")
  [[ "$down_loss" != 0 ]] && chain+=(mm-loss downlink "$down_loss")
  [[ "$up_loss" != 0 ]] && chain+=(mm-loss uplink "$up_loss")
  [[ -n "$onoff" ]] && chain+=(mm-onoff downlink "${onoff%,*}" "${onoff#*,}")
  chain+=(mm-link "/traces/$up_trace" "/traces/$down_trace")
  [[ "$queue" != infinite ]] && chain+=(--downlink-queue=droptail "--downlink-queue-args=bytes=$queue")
  local run="$name-$scene-$seed"
  local binary="${LINKSIM_BINARY:-$repo/target/linux/release/arc-linksim}"
  chain+=("--downlink-log=/results/$run.downlink.log" "--uplink-log=/results/$run.uplink.log")
  docker run --rm --privileged -v "$binary:/usr/local/bin/arc-linksim:ro" -v "$traces:/traces:ro" -v "$results:/results" \
    -e ARC_LINKSIM_LOG="${ARC_LINKSIM_LOG:-info,str0m::bwe=debug}" "$image" bash -c "
      set -e
      sysctl -q -w net.ipv4.ip_forward=1
      sysctl -q -w net.core.rmem_max=8388608 net.core.wmem_max=8388608
      chmod 777 /results
      address=\$(hostname -I | awk '{print \$1}')
      grep Udp: /proc/net/snmp > /results/$run.udp-send.before
      arc-linksim send --listen 0.0.0.0:7000 --scene $scene --seed $seed > /results/$run.send.log 2>&1 &
      runuser -u linksim -- ${chain[*]} -- sh -c \"grep Udp: /proc/net/snmp > /results/$run.udp-receive.before; arc-linksim receive --connect \$address:7000 --profile $name --out /results/$run.json 2> /results/$run.receive.log; grep Udp: /proc/net/snmp > /results/$run.udp-receive.after; cat /proc/net/dev > /results/$run.dev-receive.after\"
      wait
      grep Udp: /proc/net/snmp > /results/$run.udp-send.after
      cat /proc/net/dev > /results/$run.dev-send.after
    "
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
  profiles) printf '%s\n' "${profiles[@]}" | cut -d'|' -f1 ;;
  *) sed -n '2,12p' "$0"; exit 1 ;;
esac
