#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""A run with multiple scroll phases counts once in the group average."""
from pathlib import Path
import json
import subprocess
import sys
import tempfile


def phase(activity, fps):
    return {"activity": activity, "shown_fps": fps, "screen_age_ms": {"mean": 25, "p95": 90},
            "frozen_ms": 500, "latency_ms": {"p50": 30}, "sent_mbps": 8}


def record(folder, seed, phases):
    folder.mkdir(exist_ok=True)
    (folder / f"{seed}.json").write_text(json.dumps({"profile": "lan", "scene": "desktop", "phases": phases}))
    (folder / f"{seed}.send.log").write_text("cut for delay\ncut for loss\ncut for delay\n")
    (folder / f"{seed}.downlink.log").write_text("# trace\n0 + 300\n1 + 400\n2 - 300\n")


with tempfile.TemporaryDirectory() as work:
    first, second = Path(work) / "z", Path(work) / "a"
    record(first, 1, [phase("scroll", 10), phase("scroll", 30)])
    record(first, 2, [phase("scroll", 50)])
    record(second, 1, [phase("video", 20)])
    rows = subprocess.check_output([sys.argv[1], "summarize", first, second], text=True).splitlines()
    expected = [
        "| lan | desktop | z | 2 | 35.0 | 25.0 | 90.0 | - | - | - | - | - | 0.8 | 50.0 | 1.0 | 2.0 |",
        "| lan | desktop | a | 1 | - | - | - | 20.0 | 25.0 | 90.0 | 30.0 | 8.0 | 0.5 | 50.0 | 1.0 | 2.0 |",
    ]
    if rows[2:] != expected:
        raise RuntimeError(rows)
    (second / "1.downlink.log").unlink()
    if not subprocess.run([sys.argv[1], "summarize", second], capture_output=True).returncode:
        raise RuntimeError("missing trace accepted")
