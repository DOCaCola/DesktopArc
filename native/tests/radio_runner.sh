#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0
# Run the complete power-save profile with an emulator that dies mid-scene.
set -euo pipefail
out=$1
export LINKSIM_WORK="$out" LINKSIM_RESULTS="$out/results"
mkdir -p "$out/release"
cp "$ARC_BUILD/image.id" "$out/image.id"
export LINKSIM_BINARY="$ARC_BUILD/release/arc-linksim"
export ARC_BUILD="$out"
cat > "$out/release/arc-linksim" <<'STUB'
#!/usr/bin/env bash
set -eu
# The mounted sender and emulator normally use the same simulator binary.
exec 4<&0
arc-sender "$@" <&4 4<&- &
radio=$!
sleep 10
kill "$radio"
wait "$radio" || test $? -eq 143
exit 91
STUB
chmod +x "$out/release/arc-linksim"
if bash native/tools/linksim.sh run wifi-powersave standard 1; then
    echo "accepted power-save scene after emulator failure" >&2
    exit 1
fi
prefix="$LINKSIM_RESULTS/wifi-powersave-standard-1"
grep -qx 'ready' "$prefix.powersave.log"
grep -q '^wake_ms ' "$prefix.powersave.log"
grep -qx 'filter 91' "$prefix.exit"
grep -Eq '^sender [0-9]+$' "$prefix.exit"
grep -Eq '^receiver [0-9]+$' "$prefix.exit"
test -f "$prefix.receive.log"
test -f "$prefix.send.log"
cat "$prefix.exit"
