#!/usr/bin/env bash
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
image=arc-linksim
work="${LINKSIM_WORK:-/tmp/arc-linksim}"
results="${LINKSIM_RESULTS:-$work/results}"
traces="$work/traces"
built_binary="$repo/target/linux/release/arc-linksim"
recorded_traces=(ATT-LTE-driving TMobile-LTE-driving TMobile-UMTS-driving Verizon-LTE-driving Verizon-LTE-short)

# name|one-way delay ms|downlink|uplink|downlink queue|downlink loss|uplink loss|on/off|cross traffic|power save
# Links are a rate in Mbps, jitter-RATE or jitter-RATE-STALL for a link of
# that mean rate with Wi-Fi-like delivery and stalls of up to STALL ms (80
# by default), radio-RATE-STALL for such a link whose radio also stops in
# both directions at once for half to all of STALL ms every 6 to 10 s, as
# on a scan or a roam, or a recorded trace. The queue is drop-tail in bytes,
# or "infinite". The on/off column takes mean on and off times in seconds
# for random outages of the downlink. Cross traffic "tcp" runs a TCP
# download over the same downlink during the whole scene. Power save takes
# SLEEP,BEACON in ms for a receiving radio that sleeps after SLEEP ms
# without packets, while the access point holds the sender's packets until
# the next beacon every BEACON ms.
profiles=(
  "lan|0|500|500|1000000|0|0||"
  "wifi|1|40|33|250000|0|0||"
  "wifi-jitter|1|jitter-40|jitter-33|250000|0|0||"
  "wifi-stalls|2|jitter-20-400|jitter-20-400|64000|0|0||"
  "wifi-roam|1|radio-40-1000|radio-33-1000|250000|0|0||"
  "wifi-ac|1|250|100|1500000|0|0||"
  "wifi-ac-holds|1|jitter-250-120|jitter-100-120|1500000|0|0||"
  "wifi-powersave|1|250|100|1500000|0|0|||40,204.8"
  "wifi-busy|1|jitter-60-120|jitter-33-120|1000000|0|0||tcp"
  "cable|2|6|1|60000|0.00017|0.0001||"
  "cable-busy|2|6|1|60000|0.00017|0.0001||tcp"
  "dsl|5|2|0.256|25000|0.0005|0.00039||"
  "lte|50|50|10|infinite|0|0||"
  "3g-good|90|0.85|0.42|infinite|0.00008|0.00014||"
  "very-bad|500|1|1|infinite|0.1|0.1||"
  "vpn-uplink|9|8|50|16000|0.005|0||"
  "vpn-lossy|9|8|50|16000|0.03|0||"
  "vpn-busy|9|8|50|16000|0.005|0||tcp"
  "long-240|120|50|50|1500000|0|0||"
  "capacity-steps|10|steps|50|150000|0|0||"
  "outages|20|20|20|250000|0|0|10,0.5|"
  "lte-verizon|20|Verizon-LTE-driving|Verizon-LTE-driving|infinite|0|0||"
  "lte-verizon-short|20|Verizon-LTE-short|Verizon-LTE-short|infinite|0|0||"
  "lte-tmobile|20|TMobile-LTE-driving|TMobile-LTE-driving|infinite|0|0||"
  "lte-att|20|ATT-LTE-driving|ATT-LTE-driving|infinite|0|0||"
  "umts-tmobile|20|TMobile-UMTS-driving|TMobile-UMTS-driving|infinite|0|0||"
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

# A link of a mean rate in Mbps that delivers in batches after random gaps
# of 3 ms on average, as Wi-Fi does with frame aggregation, and stalls for
# 20 ms up to the longest stall after one batch in a thousand, as during a
# channel scan or contention. Capacity during a stall is lost. The seed
# picks the gaps, over 60 seconds that Mahimahi repeats.
jitter_trace() {
  awk -v rate="$1" -v longest="$2" -v seed="$3" -v radio_stall="${4:-0}" -v radio_seed="${5:-0}" 'BEGIN {
    # Stops of the whole radio, from a seed that both directions share.
    srand(radio_seed); stops = 0
    for (at = 6000 + 4000 * rand(); radio_stall > 0 && at < 60000; at += 6000 + 4000 * rand()) {
      stops++; stop_at[stops] = at; stop_for[stops] = radio_stall * (0.5 + 0.5 * rand())
    }
    srand(seed); t = 0; carry = 0; next_stop = 1
    while (t < 60000) {
      gap = -3 * log(1 - rand())
      carry += gap * rate / 12
      t += gap
      if (rand() < 0.001) t += 20 + (longest - 20) * rand()
      if (next_stop <= stops && t >= stop_at[next_stop]) t += stop_for[next_stop++]
      n = int(carry); carry -= n
      for (i = 0; i < n; i++) print int(t) + 1
    }
  }'
}

# Writes a trace from standard input under its name, through a temporary
# file, so runs in parallel lanes never read a half-written trace.
save_trace() {
  local temporary
  temporary="$(mktemp "$traces/partial.XXXXXX")"
  cat > "$temporary"
  mv "$temporary" "$traces/$1"
}

trace_file() {
  local link="$1" direction="$2" seed="$3"
  case "$link" in
    steps) steps_trace | save_trace "steps.$direction"; echo "steps.$direction" ;;
    jitter-*)
      # The uplink gets other gaps than the downlink.
      local stream=1 rate stall
      [[ "$direction" == up ]] && stream=2
      IFS=- read -r _ rate stall <<< "$link"
      jitter_trace "$rate" "${stall:-80}" "$((seed * 2 + stream))" | save_trace "$link-$seed.$direction"
      echo "$link-$seed.$direction"
      ;;
    radio-*)
      # Both directions stop together, and only the gaps between batches differ.
      local stream=1 rate stall
      [[ "$direction" == up ]] && stream=2
      IFS=- read -r _ rate stall <<< "$link"
      jitter_trace "$rate" 80 "$((seed * 2 + stream))" "$stall" "$seed" | save_trace "$link-$seed.$direction"
      echo "$link-$seed.$direction"
      ;;
    [0-9]*) fixed_trace "$link" | save_trace "fixed-$link.$direction"; echo "fixed-$link.$direction" ;;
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
  IFS='|' read -r _ delay down up queue down_loss up_loss onoff cross power_save <<< "$(profile_line "$name")"
  fetch_traces
  mkdir -p "$results"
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
  docker run --rm --privileged -v "$binary:/usr/local/bin/arc-linksim:ro" -v "$traces:/traces:ro" -v "$results:/results" \
    -e ARC_LINKSIM_LOG="${ARC_LINKSIM_LOG:-info,str0m::bwe=debug}" "$image" bash -c "
      set -e
      sysctl -q -w net.ipv4.ip_forward=1
      sysctl -q -w net.core.rmem_max=8388608 net.core.wmem_max=8388608
      chmod 777 /results
      address=\$(hostname -I | awk '{print \$1}')
      grep Udp: /proc/net/snmp > /results/$run.udp-send.before
      $cross_server
      $power_save_start
      arc-linksim send --listen 0.0.0.0:7000 --scene $scene --seed $seed > /results/$run.send.log 2>&1 &
      sender=\$!
      runuser -u linksim -- ${chain[*]} -- sh -c \"$cross_start grep Udp: /proc/net/snmp > /results/$run.udp-receive.before; arc-linksim receive --connect \$address:7000 --profile $name --out /results/$run.json 2> /results/$run.receive.log; $cross_stop grep Udp: /proc/net/snmp > /results/$run.udp-receive.after; cat /proc/net/dev > /results/$run.dev-receive.after\"
      wait \$sender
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
