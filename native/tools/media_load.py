#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Join the two media endpoint traces on their shared monotonic clock."""
import argparse
import csv
import json
from pathlib import Path
import socket
from statistics import mean, stdev
import subprocess
import sys
import tempfile

TRACKS = ("h264", "hevc", "av1", "sound", "microphone")
FIELDS = ("track", "id", "bytes", "due", "queued", "first", "last", "received")


def read(path):
    rows = {}
    with path.open(newline="") as stream:
        reader = csv.reader(stream)
        if tuple(next(reader)) != FIELDS:
            raise ValueError(f"{path} has an invalid header")
        for record in reader:
            if len(record) != len(FIELDS):
                raise ValueError(f"{path} has an incomplete record")
            row = dict(zip(FIELDS, map(int, record)))
            key = row["track"], row["id"]
            if key in rows:
                raise ValueError(f"{path} repeats {key}")
            rows[key] = row
    return rows


def summary(values):
    ordered = sorted(values)
    return {"mean": mean(values), "p99": ordered[int(.99 * (len(values) - 1) + .5)]}


def measure(folder, seconds, sockets=True):
    host, viewer = (read(folder / f"{side}.csv") for side in ("host", "viewer"))
    rates = (60, 60, 60, 100, 100)
    expected = {(t, i) for t, rate in enumerate(rates) for i in range(seconds * rate)}
    if not expected or any(set(side) != expected for side in (host, viewer)):
        raise ValueError("unexpected set of scheduled units")
    origin = host[0, 0]["due"]
    metrics = {}
    for track, (name, rate) in enumerate(zip(TRACKS, rates)):
        sender, receiver = (viewer, host) if name == "microphone" else (host, viewer)
        delays = {key: [] for key in ("schedule", "transport")}
        if sockets:
            delays.update(first_write=[], last_write=[])
        times, submitted, total = [], [], 0
        for i in range(seconds * rate):
            tx, rx = sender[track, i], receiver[track, i]
            due = origin + i * 1_000_000_000 // rate
            queued, received = tx["queued"], rx["received"]
            first, last = tx["first"], tx["last"]
            # Audio order is independently checked by matching each unique
            # packet in sequence. Two callbacks may share one clock tick.
            ordered = not times or received > times[-1] or (track >= 3 and received == times[-1])
            valid = (tx["due"] == rx["due"] == due > 0 and tx["bytes"] == rx["bytes"] > 0
                     and tx["received"] == rx["queued"] == rx["first"] == rx["last"] == 0
                     and due <= queued <= received and ordered)
            if sockets:
                # The receiving process can run before sendto returns to its caller.
                valid &= queued <= first <= last
            else:
                valid &= first == last == 0
            if not valid:
                raise ValueError(f"incomplete or inconsistent {name} sample {i}: {tx}, {rx}")
            delays["schedule"].append((received - due) / 1e6)
            delays["transport"].append((received - queued) / 1e6)
            if sockets:
                delays["first_write"].append((first - queued) / 1e6)
                delays["last_write"].append((last - queued) / 1e6)
            times.append(received)
            submitted.append(queued)
            total += tx["bytes"]
        intervals = [(b - a) / 1e6 for a, b in zip(times, times[1:])]
        metrics[name] = {f"{label}_{stat}_ms": n for label, series in delays.items()
                         for stat, n in summary(series).items()}
        metrics[name].update(interval_p99_ms=summary(intervals)["p99"],
                             frozen_ms=sum(dt for dt in intervals if dt >= 180),
                             units_per_second=len(times) / seconds, useful_mbps=total * 8 / seconds / 1e6)
        if track < 3:
            ages = []
            j, since = 0, origin
            for at in range(origin, origin + seconds * 1_000_000_000, 1_000_000):
                while j < len(times) and times[j] <= at:
                    since = max(since, submitted[j])
                    j += 1
                ages.append((at - since) / 1e6)
            metrics[name].update(mean_age_ms=mean(ages),
                                 age_p95_ms=sorted(ages)[int(.95 * (len(ages) - 1) + .5)])
    return metrics


def collect(folder, seeds):
    runs = [measure(folder / str(seed), 12) for seed in seeds]
    return {f"{name}.{metric}": {"mean": mean(values), "sd": stdev(values), "n": len(values)}
            for name in TRACKS for metric in runs[0][name]
            for values in [[run[name][metric] for run in runs]]}


def compare(reference, candidate):
    if reference.keys() != candidate.keys():
        raise ValueError("unmatched metrics")
    results = {}
    for key, target in reference.items():
        current = candidate[key]
        if current["n"] != target["n"]:
            raise ValueError(f"different sample counts for {key}")
        delta = current["mean"] - target["mean"]
        met = delta >= 0 if key.endswith((".units_per_second", ".useful_mbps")) else delta <= 0
        results[key] = {"reference": target, "candidate": current, "difference": delta, "met": met}
    return results


def smoke(binary, fixtures):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        media = root / "input.bin"
        subprocess.run([binary, "prepare", fixtures, "2", "9101", media], check=True, timeout=15)
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            address = f"127.0.0.1:{sock.getsockname()[1]}"
        with subprocess.Popen([binary, "host", address, media, root / "host.csv"]) as server:
            try:
                subprocess.run([binary, "viewer", address, media, root / "viewer.csv"], check=True, timeout=30)
                if server.wait(timeout=5):
                    raise RuntimeError("media host failed")
            finally:
                if server.poll() is None:
                    server.kill()
        return measure(root, 2, sys.platform.startswith("linux"))


def main():
    parser = argparse.ArgumentParser()
    modes = parser.add_subparsers(dest="mode", required=True)
    test = modes.add_parser("smoke")
    test.add_argument("binary", type=Path)
    test.add_argument("fixtures", type=Path)
    run = modes.add_parser("check")
    run.add_argument("folder", type=Path)
    run.add_argument("seconds", type=int)
    reference = modes.add_parser("reference")
    reference.add_argument("folder", type=Path)
    score = modes.add_parser("score")
    score.add_argument("file", type=Path)
    score.add_argument("folder", type=Path)
    args = parser.parse_args()
    passed = True
    if args.mode == "smoke":
        data = smoke(args.binary, args.fixtures)
    elif args.mode == "check":
        data = measure(args.folder, args.seconds)
    elif args.mode == "reference":
        data = collect(args.folder, range(1, 21))
    else:
        data = compare(json.loads(args.file.read_text()), collect(args.folder, range(1, 21)))
        passed = all(row["met"] for row in data.values())
    print(json.dumps(data, indent=2, allow_nan=False))
    return 0 if passed else 1


if __name__ == "__main__":
    sys.exit(main())
