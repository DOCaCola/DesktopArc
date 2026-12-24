#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Validate the packet paths and both nominated relay candidates in a test container."""
from collections import Counter
import json
from pathlib import Path
import re
import subprocess
import sys


def require(condition, message):
    if not condition:
        raise ValueError(message)


def verify(capture):
    mode = capture.stem
    log = capture.with_suffix(".log").read_text()
    stats = capture.with_suffix(".stats").read_text()
    require("\n0 packets dropped by kernel" in stats, "incomplete capture")
    pairs = re.findall(r"127\.0\.0\.1 (\d+) typ relay .*? -> .*?127\.0\.0\.1 (\d+) typ relay", log)
    failed = mode in ("proxy-bad-tls", "untrusted-tls", "bad-turn-tls")
    generations = 3 if mode == "proxy-cut-tls" else 1
    if failed:
        require("rejected " + mode in log and not pairs, "invalid negative test")
    else:
        require(len(pairs) == generations * 2 and all(x == y[::-1] for x, y in zip(pairs[::2], pairs[1::2])), "nominated route mismatch")
        require(log.count("10 channels and protobuf Hello passed") == generations and log.count("Opus payloads passed") == generations,
                "incomplete session")
    if mode == "proxy-blackhole-tls":
        require("ICE consent expired" in log, "connection survived consent timeout")
    if mode == "proxy-cut-tls":
        require("ICE terminated" in log, "connection survived lost stream")
    server = 39479 if mode.endswith("tls") else 39478
    allowed = {server}
    if mode.startswith("proxy-"):
        allowed.add(39480)
    if mode == "proxy-bad-tls":
        allowed.remove(server)
    counts = Counter()
    for proto in ("tcp", "udp"):
        output = subprocess.check_output(["tcpdump", "-tt", "-nn", "-r", str(capture), proto],
                                         text=True, stderr=subprocess.PIPE)
        for line in output.splitlines():
            ports = re.search(r"\bIP 127\.0\.0\.1\.(\d+) > 127\.0\.0\.1\.(\d+):", line)
            require(ports, "unexpected IP packet " + line)
            src, dst = ports.groups()
            if mode == "remote-tls" and dst == "39500":
                require(proto == "udp" and src in {a for a, _ in pairs}, "direct host check")
            elif (src, dst) in pairs:
                require(proto == "udp", "unexpected relay leg")
            else:
                require(proto == ("udp" if mode == "udp" else "tcp"), "unexpected direct flow " + line)
                require({int(src), int(dst)} & allowed, "unauthorized destination " + line)
            counts[int(src), int(dst)] += 1
    for port in allowed:
        clients = {dst for src, dst in counts if src == port and (dst, src) in counts}
        require(len(clients) == (1 if failed else 2 * generations), "missing allocation or proxy leg")
    for src, dst in pairs:
        require(counts[int(src), int(dst)] > 0, "missing relay traffic")
    return dict(mode=mode, packets=sum(counts.values()), flows=len(counts), route=pairs)


if __name__ == "__main__":
    for directory in sys.argv[1:]:
        folder = Path(directory)
        for capture in sorted(folder.glob("*.pcap")):
            print(json.dumps(verify(capture)))
        policy = (folder / "filter.log").read_text()
        for dropped in re.findall(r"^\s*(\d+)\s+\d+\s+DROP\b", policy, re.M):
            require(int(dropped) == 0, "attempted direct traffic")
