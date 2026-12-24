#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0
run_profile() {
  local name="$1" scene="${2:-standard}" seed="${3:-1}"
  local definition delay down up queue down_loss up_loss onoff cross power_save schedule
  definition=$(profile_line "$name") || return 1
  IFS='|' read -r _ delay down up queue down_loss up_loss onoff cross power_save schedule <<< "$definition"
  [[ "$seed" =~ ^[0-9]+$ && "$scene" =~ ^[a-zA-Z0-9_-]+$ ]] || return 1
  if [[ -n "$schedule" && "$scene" != standard ]]; then
    echo "$name requires the standard scene" >&2
    return 1
  fi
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
  chain+=("--downlink-log=/results/$run.downlink.log" "--uplink-log=/results/$run.uplink.log")
  # Only the emulator needs to create nested network namespaces. Its
  # container runs on a private bridge without access to external networks.
  docker run --rm --network "$network" --cap-add=NET_ADMIN --cap-add=SYS_ADMIN --device=/dev/net/tun \
      --sysctl net.ipv4.ip_forward=1 --sysctl net.core.rmem_max=8388608 --sysctl net.core.wmem_max=8388608 \
      -v "$sender:/usr/local/bin/arc-sender:ro" -v "$receiver:/usr/local/bin/arc-receiver:ro" \
      -v "$built_binary:/usr/local/bin/arc-linksim:ro" -v "$traces:/traces:ro" -v "$results:/artifacts" \
      -v "$repo/native/tools/emulate.sh:/emulate.sh:ro" \
      -e ARC_LINKSIM_LOG="${ARC_LINKSIM_LOG:-info}" "$image" bash /emulate.sh \
      "$run" "$name" "$scene" "$seed" "$cross" "$power_save" "$schedule" "${chain[@]}"
}
