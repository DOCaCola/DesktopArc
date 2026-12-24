#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Compare socket call boundaries with the local sender's track timestamps."""
from collections import Counter, defaultdict
import json
from pathlib import Path
import sys


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def summary(samples):
    if not samples:
        return None
    samples.sort()
    return {f"p{p}": round(samples[(len(samples) - 1) * p // 100] / 1000, 3) for p in (50, 95, 99, 100)}


def analyze(path):
    groups = defaultdict(list)
    streams = {}
    seen = set()
    for line in path.read_text().splitlines():
        if line.startswith("stats "):
            _, mode, *values = line.split()
            streams[mode] = list(map(int, values))
        if line.startswith("timing "):
            _, mode, phase, seq, *values = line.split()
            require((mode, seq) not in seen, "duplicate timing record")
            seen.add((mode, seq))
            groups[mode, phase].append(list(map(int, values)))
    require(set(streams) == {"direct", "udp", "tcp", "tls", "proxy-tcp", "proxy-tls"}, "missing mode")
    require(len(groups) == 2 * len(streams), "missing phase")
    for mode, (queued_count, written, rejected, failed) in streams.items():
        stream = mode not in ("direct", "udp")
        require(not failed and queued_count == written, "unflushed transport " + mode)
        drops = 0
        for phase, count in (("paced", 1000), ("burst", 600)):
            group = groups[mode, phase]
            require(len(group) == count, "short run " + mode)
            totals = Counter()
            times = defaultdict(list)
            for release, enter, leave, accepted, queued, start, end, result, arrival in group:
                require(0 < release <= enter <= leave, "invalid send times")
                times["track_call"].append(leave - enter)
                if accepted < 0:
                    require(not arrival and not end, "rejected packet delivered")
                    totals["rejected"] += 1
                if queued == -1:
                    require(stream and accepted < 0, "queue rejection hidden by sender")
                    drops += 1
                if not end:
                    require(accepted < 0 and not arrival, "untraced accepted packet")
                    continue
                require(enter <= start <= end and result > 0, "invalid socket interval")
                if stream:
                    require(enter <= queued <= leave and queued <= start, "invalid queue interval")
                    times["queue_to_writer"].append(start - queued)
                else:
                    require(queued == 0 and end <= leave, "UDP write outside track send")
                times["release_to_writer"].append(start - release)
                times["write_call"].append(end - start)
                totals["writes"] += 1
                if arrival:
                    require(arrival >= start, "arrival precedes send")
                    totals["arrived"] += 1
                    times["release_to_arrival"].append(arrival - release)
                else:
                    totals["missing_after_write"] += 1
            if phase == "paced":
                require(totals["writes"] == count and totals["arrived"] > 0, "paced delivery " + mode)
            yield dict(mode=mode, phase=phase, packets=count, counts=totals,
                       microseconds={name: summary(values) for name, values in times.items()})
        require(drops == rejected, "queue drop accounting " + mode)


if __name__ == "__main__":
    print(json.dumps(list(analyze(Path(sys.argv[1]))), indent=2))
