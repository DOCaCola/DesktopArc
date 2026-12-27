#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Compare standard-scene means against a complete baseline with no regression allowance."""
import argparse
from collections import defaultdict
import hashlib
import json
import math
import re
from pathlib import Path
import statistics as stats

# Run count and minimum configured path delay in milliseconds.
PROFILES = {"lan": (5, 0), "long-240": (5, 240), "vpn-lossy": (20, 18), "cable-busy": (20, 4)}
# Standard scene throughout. The extended group has a separate baseline.
# Repeat radio traces, power save, loss, outages and competing traffic across 20 seeds.
EXTENDED = {
    "wifi-stalls": (20, 4), "wifi-roam": (20, 2), "wifi-powersave": (20, 2),
    "capacity-steps": (5, 20), "vpn-uplink": (20, 18), "outages": (20, 40),
    "vpn-busy": (20, 18),
}
SUITES = {"primary": PROFILES, "extended": EXTENDED, "burst": {"burst-loss": (20, 20)},
          "files": {"file-busy": (20, 20)}}
HIGHER = {"shown_fps", "useful_mbps", "file_mbps"}
METRICS = ("shown_fps", "useful_mbps", "interval_p99_ms", "mean_age_ms", "age_p95_ms", "frozen_ms")
# These need the log of every frame.
LOGGED = {"useful_mbps", "interval_p99_ms", "frozen_ms"}
PHASES = ("scroll", "video")
# Index, name and start in seconds. Each lasts 12 seconds.
MOTION = ((1, "scroll", 8), (3, "video", 26))
POLICY = "match-or-exceed"


BURSTS = ((1, 9), (1, 12), (1, 15), (1, 18), (3, 27), (3, 30), (3, 33), (3, 36))
LENGTHS = (2, 4, 8, 16)


def metrics(key):
    if key == "burst-loss":
        return METRICS + tuple(f"recovery_{length}_ms" for length in LENGTHS)
    if key == "file-busy":
        return METRICS + ("file_mbps", "input_mean_ms", "input_p99_ms", "scheduled_input_mean_ms",
                          "scheduled_input_p99_ms", "control_mean_ms", "control_p99_ms",
                          "first_write_mean_ms", "first_write_p99_ms", "last_write_mean_ms", "last_write_p99_ms")
    return METRICS


def socket_samples(sender, phases):
    boundaries = (0, 480, 1200, 1560, 2280, 2520)
    if ([p["seconds"] for p in phases] != [8, 12, 6, 12, 4] or
            any(not 0 <= p["frames_sent"] <= p["seconds"] * 60 for p in phases)):
        raise ValueError("invalid standard scene")
    expected = [i for i, phase in enumerate(phases) for _ in range(phase["frames_sent"])]
    samples = {phase: defaultdict(list) for phase in PHASES}
    keyframes = set()
    count = finished = 0
    last_tick = -1
    previous = 0
    end = replaced = False
    for line in sender.read_text().splitlines():
        if "frame_tx," in line:
            seq, _, _, _, key = line.split("frame_tx,")[1].split(",")
            if key in ("true", "1"):
                keyframes.add(int(seq))
        if line.startswith("socket_end,"):
            _, sent, completed, invalid = line.split(",")
            if end or int(sent) != count or int(completed) != finished or int(invalid) or replaced:
                raise ValueError("failed socket write")
            end = True
        if not line.startswith("socket_frame,"):
            continue
        seq, phase, stamp, queued, first, last = map(int, line.split(",")[1:])
        tick = (stamp + 750) // 1500
        if (end or count >= len(expected) or seq != count or phase != expected[count] or
                not boundaries[phase] <= tick < boundaries[phase+1] or tick <= last_tick or
                abs(stamp - tick*1500) > 1 or not 0 < queued or
                (first or last) and not max(queued, previous) <= first or last and last < first):
            raise ValueError("invalid frame socket timestamps")
        count += 1
        last_tick = tick
        # Only a keyframe may replace frames that still wait.
        if not last:
            replaced = True
            continue
        if replaced and seq not in keyframes:
            raise ValueError("dropped frame without a keyframe")
        replaced = False
        finished += 1
        previous = last
        if phase in (1, 3):
            values = samples[PHASES[phase // 2]]
            values["first_write"].append((first - queued) / 1e6)
            values["last_write"].append((last - queued) / 1e6)
    if not end or count != len(expected) or not all(samples.values()):
        raise ValueError("missing frame socket observations")
    return samples


def competition_metrics(sender, receiver, phases):
    def events(path, allowed):
        result = defaultdict(list)
        for line in path.read_text().splitlines():
            if not line.startswith("load_"):
                continue
            kind, key, at = line[5:].split(",")
            if kind not in allowed:
                raise ValueError("unexpected traffic event")
            pair = int(key), int(at)
            if result[kind] and pair[1] < result[kind][-1][1]:
                raise ValueError("traffic clock moved backwards")
            result[kind].append(pair)
        return result

    host = events(sender, {"offer", "host", "reply", "cancel"})
    client = events(receiver, {"accept", "input", "probe", "return", "chunk", "end"})
    [(transfer, start)] = host["offer"]
    [(accepted, begin)] = client["accept"]
    [(total, cancelled)] = host["cancel"]
    [(received, finished)] = client["end"]
    if (transfer != start or transfer != accepted or not 0 < start <= begin or
            not start + 40_000_000 <= cancelled <= finished or
            total != received or total < 8 * 1024**2 or total != len(client["chunk"]) * 65536):
        raise ValueError("incomplete competing file transfer")
    for number, (offset, at) in enumerate(client["chunk"], 1):
        if not begin <= at <= finished or offset != number * 65536:
            raise ValueError("unordered file traffic")
    if len(client["input"]) != 800 or len(host["host"]) != 800:
        raise ValueError("incomplete input stream")
    samples = socket_samples(sender, phases)
    for index, ((seq, sent), (seen, arrived)) in enumerate(zip(client["input"], host["host"]), 1):
        due = start + 1_000_000 + (index - 1) * 50_000
        if seq != index or seq != seen or not due <= sent <= arrived or sent >= start + 42_000_000:
            raise ValueError("invalid input timing or ordering")
        for _, phase, second in MOTION:
            if second * 1e6 <= due - start < (second + 12) * 1e6:
                samples[phase]["input"].append((arrived - sent) / 1000)
                samples[phase]["scheduled_input"].append((arrived - due) / 1000)
    expected = []
    for seq, sent in client["input"]:
        if not expected or seq - expected[-1][0] >= (2 if sent < finished else 20):
            expected.append((seq, sent))
    if (client["probe"] != expected or len(host["reply"]) != len(expected) or
            len(client["return"]) != len(expected)):
        raise ValueError("incomplete control stream")
    for (seq, sent), (probe, reply), (echo, at) in zip(client["probe"], host["reply"], client["return"]):
        if sent != probe or sent != echo or not sent <= reply <= at:
            raise ValueError("unmatched control reply")
        due = 1_000_000 + (seq - 1) * 50_000
        for _, phase, second in MOTION:
            if second * 1e6 <= due < (second + 12) * 1e6:
                samples[phase]["control"].append((at - sent) / 1000)
    values = {}
    for _, phase, second in MOTION:
        chunks = sum(second * 1e6 <= at - start < (second + 12) * 1e6 for _, at in client["chunk"])
        if not chunks:
            raise ValueError("no file delivery during motion")
        values[phase, "file_mbps"] = chunks * 65536 * 8 / 12e6
        for name, points in samples[phase].items():
            values[phase, name + "_mean_ms"] = stats.mean(points)
            values[phase, name + "_p99_ms"] = sorted(points)[math.ceil(.99 * len(points)) - 1]
    return values


def burst_events(log):
    lines = iter(log.read_text().splitlines())
    if next(lines, None) != "ready":
        raise ValueError("burst filter not ready")
    events = []
    previous_time = previous_frame = -1
    for index, (phase, second) in enumerate(BURSTS):
        length = LENGTHS[index % 4]
        for offset in range(length):
            fields = next(lines, "").split(",")
            if fields[0] != "drop":
                raise ValueError("missing packet drop")
            number, seq, frame, ticks, when = map(int, fields[1:])
            if (number != index or not 0 <= seq <= 65535 or frame < 0 or when <= 0 or
                    not second * 90000 <= ticks < (second + 1) * 90000):
                raise ValueError("incorrect burst")
            if offset == 0:
                if frame <= previous_frame or when <= previous_time:
                    raise ValueError("overlapping bursts")
                events.append((phase, length, frame, when))
            elif (seq != (previous_seq + 1) % 65536 or when < previous_time or
                  ticks < previous_ticks or frame != previous_frame + (ticks != previous_ticks)):
                raise ValueError("non-consecutive burst")
            previous_seq, previous_frame, previous_ticks, previous_time = seq, frame, ticks, when
    if next(lines, None) is not None:
        raise ValueError("extra packet drops")
    return events


def recovery_times(events, sender, receiver):
    sent = {}
    for line in sender.read_text().splitlines():
        if "frame_tx," in line:
            seq, phase, stamp, size, _ = line.split("frame_tx,")[1].split(",")
            if int(seq) in sent:
                raise ValueError("duplicate sender frame")
            sent[int(seq)] = (int(phase), int(stamp), int(size))
    eligible = []
    for seq, phase, stamp, received, ready, size, shown in eligible_frames(receiver):
        if (sent.get(seq) != (phase, stamp, size) or size <= 0 or
                not 0 < stamp <= received <= ready or shown not in ("true", "1")):
            raise ValueError("unverified eligible frame")
        eligible.append((seq, phase, ready))
    times = {}
    for i, (phase, length, frame, start) in enumerate(events):
        if frame not in sent or sent[frame][0] != phase or sent[frame][1] > start:
            raise ValueError("unverified loss origin")
        end = events[i+1][3] if i+1 < len(events) else math.inf
        first = min((at for seq, part, at in eligible if phase == part and seq >= frame and start <= at < end),
                    default=None)
        if first is None:
            raise ValueError("no recovery in motion window")
        times[PHASES[phase // 2], f"recovery_{length}_ms"] = (first - start) / 1000
    return times


def distribution(samples):
    if not samples:
        return None
    return dict(n=len(samples), mean=stats.mean(samples), sd=stats.stdev(samples) if len(samples) > 1 else None,
                minimum=min(samples), maximum=max(samples))


def eligible_frames(log):
    for line in log.read_text().splitlines():
        _, marker, record = line.partition("frame_rx,")
        if not marker:
            continue
        seq, phase, stamp, received, ready, size, shown, _ = record.split(",")
        if int(ready):
            yield int(seq), int(phase), int(stamp), int(received), int(ready), int(size), shown


def read_eligible(log):
    sizes = defaultdict(dict)
    for seq, phase, _, _, _, size, _ in eligible_frames(log):
        if seq in sizes[phase]:
            raise ValueError(f"{log} repeated frame {seq}")
        sizes[phase][seq] = size
    return sizes


def picture_waits(sender, receiver):
    """Sorted waits for the next picture in milliseconds, per motion phase.

    A phase starts and ends with a wait. The reports of older simulators leave both out, so a picture that
    stays frozen until the end of a phase looks perfect there.
    """
    origin = next(int(line.split("frame_tx,")[1].split(",")[2])
                  for line in sender.read_text().splitlines() if "frame_tx," in line)
    shown = defaultdict(list)
    for _, phase, _, received, _, _, _ in eligible_frames(receiver):
        shown[phase].append(received)
    waits = {}
    for index, name, second in MOTION:
        first, end = origin + second * 1_000_000, origin + (second + 12) * 1_000_000
        times = [first, *sorted(at for at in shown[index] if at < end), end]
        waits[name] = sorted((later - at) / 1000 for at, later in zip(times, times[1:]))
    return waits


def radio_active(log):
    if not log.is_file():
        return False
    lines = log.read_text().splitlines()
    if len(lines) < 4 or lines[0] != "ready":
        return False
    previous = 0
    positive = False
    for line in lines[1:-2]:
        match = re.fullmatch(r"wake_ms ([0-9]+(?:\.[0-9]+)?(?:e[+-]?[0-9]+)?) ([0-9]+)", line)
        if not match or int(match[2]) < previous or not math.isfinite(float(match[1])):
            return False
        previous = int(match[2])
        positive |= float(match[1]) > 0
    start = re.fullmatch(r"draining ([0-9]+) ([0-9]+)", lines[-2])
    end = re.fullmatch(r"drained ([0-9]+) ([0-9]+)", lines[-1])
    return bool(positive and start and end and start[1] == end[1]
                and previous <= int(start[2]) <= int(end[2]))


def sustained_download(log):
    if not log.is_file():
        return False
    text = log.read_text()
    if " connected to " not in text:
        return False
    # Match the one-second iperf stream, excluding the final long summary.
    # A congested connection can legitimately transfer zero bytes in a bin.
    # Require continuous reporting and actual bytes in each motion phase.
    end = 0.0
    traffic = [False, False]
    for match in re.finditer(r"^\[\s*\d+\]\s+([\d.]+)-([\d.]+)\s+sec\s+([\d.]+)\s+[KMGT]?Bytes\s+"
                             r"[\d.]+\s+[KMGT]?bits/sec", text, re.MULTILINE):
        start, stop, size = map(float, match.groups())
        if start != end or not 0 < stop - start < 2:
            return False
        end = stop
        for i, (first, last) in enumerate(((8, 20), (26, 38))):
            if first <= start and stop <= last and size > 0:
                traffic[i] = True
        if end >= 42:
            return all(traffic)
    return False


def summarize(folder, key, runs, floor):
    counts = defaultdict(list)
    values = {a: defaultdict(list) for a in PHASES}
    rtts = []
    hashes = {}
    receiver_hashes = {}
    evidence = {}
    for seed in range(1, runs + 1):
        path = folder / f"{key}-standard-{seed}.json"
        if not path.is_file():
            counts["missing_or_setup_failed"].append(seed)
            continue
        if not path.with_suffix(".udp-send.after").is_file() or not path.with_suffix(".udp-receive.after").is_file():
            counts["incomplete_run"].append(seed)
        if path.with_suffix(".failed").exists():
            counts["run_failed"].append(seed)
        raw = path.read_bytes()
        hashes[path.name] = hashlib.sha256(raw).hexdigest()
        report = json.loads(raw)
        if report["profile"] != key or report["scene"] != "standard" or len(report["seconds"]) != 42:
            raise ValueError("unexpected report " + str(path))
        observed = [s["round_trip_ms"] for s in report["seconds"] if s["round_trip_ms"] is not None]
        if not observed or stats.median(observed) < floor:
            counts["invalid_rtt"].append(seed)
        else:
            rtts.append(stats.median(observed))
        if key == "wifi-powersave" and not radio_active(path.with_suffix(".powersave.log")):
            counts["missing_power_save"].append(seed)
        if key in {"cable-busy", "vpn-busy"} and not all(
                sustained_download(path.with_suffix(suffix)) for suffix in (".cross-server.log", ".cross.log")):
            counts["missing_cross_traffic"].append(seed)
        receiver = path.with_suffix(".receive.log")
        if not receiver.is_file():
            counts["missing_receive_log"].append(seed)
            continue
        receiver_hashes[receiver.name] = hashlib.sha256(receiver.read_bytes()).hexdigest()
        sizes = read_eligible(receiver)
        if sizes:
            waits = picture_waits(path.with_suffix(".send.log"), receiver)
        else:
            counts["no_frame_log"].append(seed)
        if key == "file-busy":
            try:
                sender = path.with_suffix(".send.log")
                result = competition_metrics(sender, receiver, report["phases"])
                evidence[sender.name] = hashlib.sha256(sender.read_bytes()).hexdigest()
                for (phase, metric), value in result.items():
                    values[phase][metric].append(value)
            except (FileNotFoundError, ValueError):
                counts["invalid_file_evidence"].append(seed)
        if key == "burst-loss":
            try:
                log = path.with_suffix(".burst.log")
                events = burst_events(log)
                evidence[log.name] = hashlib.sha256(log.read_bytes()).hexdigest()
                if sizes:
                    sender = path.with_suffix(".send.log")
                    times = recovery_times(events, sender, receiver)
                    evidence[sender.name] = hashlib.sha256(sender.read_bytes()).hexdigest()
                    for (phase, metric), ms in times.items():
                        values[phase][metric].append(ms)
            except (FileNotFoundError, ValueError):
                counts["invalid_burst_evidence"].append(seed)
                continue
        for index, name, _ in MOTION:
            p = report["phases"][index]
            if p["activity"] != name or p["seconds"] != 12:
                raise ValueError("unexpected motion phase " + str(path))
            if not p["frames_shown"]:
                counts["empty_" + name].append(seed)
                continue
            dst = values[name]
            if sizes:
                if len(sizes[index]) != p["frames_shown"]:
                    raise ValueError("eligible frame count " + str(path))
                dst["useful_mbps"].append(sum(sizes[index].values()) * 8 / 1e6 / p["seconds"])
                gaps = waits[name]
                dst["interval_p99_ms"].append(gaps[math.floor((len(gaps) - 1) * .99 + .5)])
                dst["frozen_ms"].append(sum(gap for gap in gaps if gap >= 180))
            dst["shown_fps"].append(p["shown_fps"])
            dst["mean_age_ms"].append(p["screen_age_ms"]["mean"])
            dst["age_p95_ms"].append(p["screen_age_ms"]["p95"])
    return dict(expected=runs, reports=len(hashes), issues=dict(counts), median_rtt_ms=distribution(rtts),
                phases={name: {metric: distribution(samples) for metric, samples in metrics.items()}
                        for name, metrics in values.items()}, hashes=hashes,
                receiver_hashes=receiver_hashes, evidence_hashes=evidence)


def measure(folder, profiles=PROFILES):
    return {key: summarize(folder, key, n, floor) for key, (n, floor) in profiles.items()}


def complete(info, expected):
    return (info and info["n"] == expected and math.isfinite(info["mean"]) and info["mean"] >= 0)


def limits(reference, payload_reference=None, profiles=PROFILES):
    # Use the stock series for every observable. A separately instrumented run provides
    # eligible bytes, waits and recovery times when stock lacks frame logs.
    if (reference.keys() != profiles.keys() or
            (payload_reference is not None and payload_reference.keys() != profiles.keys())):
        raise ValueError("reference does not match the selected suite")
    result = {}
    for key, (expected, _) in profiles.items():
        stock = reference[key]
        payload = payload_reference[key] if payload_reference is not None else stock
        allowed = {"no_frame_log"} if payload_reference is not None else set()
        if (stock["reports"] != expected or payload["reports"] != expected or
                set(stock["issues"]) - allowed or payload["issues"]):
            raise ValueError(f"invalid or incomplete reference for {key}")
        result[key] = {}
        for phase in PHASES:
            result[key][phase] = {}
            for metric in metrics(key):
                source = payload if metric in LOGGED or metric.startswith("recovery_") else stock
                info = source["phases"][phase].get(metric)
                if not complete(info, expected):
                    raise ValueError(f"incomplete reference for {key} {phase} {metric}")
                direction = "min" if metric in HIGHER else "max"
                result[key][phase][metric] = {direction: info["mean"]}
    return result


def compare(matrix, baseline, profiles=PROFILES):
    if matrix.keys() != profiles.keys():
        raise ValueError("candidate does not match the selected suite")
    if baseline.get("policy") != POLICY:
        raise ValueError("comparison requires a match-or-exceed reference")
    thresholds = limits(baseline["reference"], baseline.get("payload_reference"), profiles)
    if thresholds != baseline["limits"]:
        raise ValueError("limits differ from measured reference means")
    for key, (expected, _) in profiles.items():
        group = matrix[key]
        failures = []
        for phase in PHASES:
            for name, test in thresholds[key][phase].items():
                value = group["phases"][phase].get(name)
                if (not complete(value, expected) or
                        value["mean"] < test.get("min", 0) or value["mean"] > test.get("max", math.inf)):
                    failures.append([phase, name])
        group["outside_or_missing"] = failures
        group["complete_within_limits"] = (group["reports"] == expected and not failures and not group["issues"])
    return all(group["complete_within_limits"] for group in matrix.values())


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("folder", type=Path, nargs="?")
    cli.add_argument("--suite", choices=SUITES, default="primary")
    cli.add_argument("--profile", help="limit measurement and comparison to one profile in the suite")
    opt = cli.add_mutually_exclusive_group()
    opt.add_argument("--plan", action="store_true", help="print profile, seed count and minimum RTT in ms")
    opt.add_argument("--freeze", type=Path, help="write the exact reference means once")
    opt.add_argument("--compare", type=Path, help="exit 1 for any regression, failed run or missing result")
    cli.add_argument("--payload-reference", type=Path, help="instrumented folder for eligible bytes, waits and burst recovery")
    args = cli.parse_args()
    if args.payload_reference and not args.freeze:
        cli.error("--payload-reference requires --freeze")
    profiles = SUITES[args.suite]
    if args.profile:
        if args.profile not in profiles:
            cli.error("unknown profile for this suite")
        profiles = {args.profile: profiles[args.profile]}
    if args.plan:
        if args.folder:
            cli.error("--plan does not read a result folder")
        for profile, (seeds, floor) in profiles.items():
            print(profile, seeds, floor)
        raise SystemExit(0)
    if not args.folder:
        cli.error("a result folder is required")
    matrix = measure(args.folder, profiles)
    passed = True
    if args.freeze:
        payload = measure(args.payload_reference, profiles) if args.payload_reference else None
        baseline = dict(policy=POLICY, limits=limits(matrix, payload, profiles), reference=matrix, payload_reference=payload)
        with args.freeze.open("x") as f:
            json.dump(baseline, f, indent=2, allow_nan=False)
    if args.compare:
        passed = compare(matrix, json.loads(args.compare.read_text()), profiles)
    print(json.dumps(matrix, allow_nan=False, indent=2))
    raise SystemExit(0 if passed else 1)
