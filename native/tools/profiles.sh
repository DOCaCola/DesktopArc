#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0

# name|one-way delay ms|downlink|uplink|downlink queue|downlink loss|uplink loss|on/off|cross traffic|power save|loss schedule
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

# Controlled workloads use the standard-scene media clock.
standard_profiles=(
  "fixed-outages|20|20|20|250000|0|0||||outages"
  "burst-loss|10|50|50|1500000|0|0||||burst"
  "file-busy|10|50|50|250000|0|0||files"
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
  chmod 644 "$temporary"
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
  local revision=f1346c38c415abfc98626dd82450f49a57033603
  local checksums="$repo/native/tools/traces.sha256" sum file temporary
  mkdir -p "$traces"
  while read -r sum file; do
    if [[ -s "$traces/$file" ]] && [[ "$(shasum -a 256 < "$traces/$file" | cut -d' ' -f1)" == "$sum" ]]; then
      continue
    fi
    temporary="$(mktemp "$traces/partial.XXXXXX")"
    if ! curl -fsS "https://raw.githubusercontent.com/ravinet/mahimahi/$revision/traces/$file" -o "$temporary" ||
        [[ "$(shasum -a 256 < "$temporary" | cut -d' ' -f1)" != "$sum" ]]; then
      rm -f "$temporary"
      echo "Unable to verify recorded trace $file" >&2
      return 1
    fi
    chmod 644 "$temporary"
    mv "$temporary" "$traces/$file"
  done < "$checksums"
}
