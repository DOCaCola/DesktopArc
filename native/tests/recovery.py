#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Check an isolated simulator run using the queue and both endpoint logs."""
import json
from pathlib import Path
import sys


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def frames(path, prefix):
    # The runner terminates both simulators after observing a post-loss inter frame.
    # An interrupted log write has no record terminator.
    for line in path.read_text().split("\n")[:-1]:
        if prefix in line:
            yield [int(n) for n in line.split(prefix)[1].replace("true", "1").replace("false", "0").split(",")]


def verify(base):
    mode = base.name.split("-")[-1]
    events = [line.split() for line in base.with_suffix(".events").read_text().splitlines()[1:]]

    def rows(name):
        return [r for r in events if r[1] == name]

    drops, markers, repairs, nacks = map(rows, ("drop", "marker", "repair", "nack"))
    require(len(drops) == len(markers) == 1, "expected one drop and one marker")
    require(0 < (int(markers[0][2]) - int(drops[0][2])) % 65536 < 100, "drop outside reference NACK history")
    require(nacks and repairs, "no NACK or no RTX")
    require(len({r[3] for r in drops + repairs}) == len(repairs) + 1, "reused transport ID")
    kept = [r for r in repairs if "keep=1" in r]
    require(len(rows("released")) == sum("after_marker=0" in r for r in kept), "early RTX")
    transmitted = {f[0]: f for f in frames(base.with_suffix(".send"), "frame_tx,")}
    received = list(frames(base.with_suffix(".receive"), "frame_rx,"))
    require(len({f[0] for f in received}) == len(received), "duplicate frame")
    for seq, phase, sent, _, eligible, size, _, key in received:
        require(transmitted[seq] == [seq, phase, sent, size, key], "partial or corrupt frame")
    shown = [f for f in received if f[4]]
    require(shown and shown[0][7], "no usable keyframe")
    require(any(not f[7] for f in shown), "no subsequent inter frame")
    if mode == "expire":
        require(not kept and not any(f[0] == 0 for f in received), "incomplete frame accepted")
        requests = rows("pli")
        require(requests, "no keyframe request")
        if "-cpp-" in base.name:
            # The receiver keeps asking for the packet. After a second it also
            # asks for a keyframe. The queue sees both a little later.
            require(not list(frames(base.with_suffix(".receive"), "frame_loss,")), "gave up the frame")
            require(len(nacks) > 5, "missing retries")
            require(int(requests[0][0]) >= int(nacks[0][0]) + 990000, "early keyframe request")
        else:
            require(len(nacks) == 5, "missing retries")
    else:
        require(kept and shown[0][0] == 0, "missing repaired frame")
        require(shown[0][4] >= int(markers[0][0]), "display before marker")
        if mode == "retry":
            require(len(nacks) >= 2 and "keep=0" in repairs[0], "no retry")
    return dict(case=base.name, nacks=len(nacks), repairs=len(repairs), frame=shown[0][0],
                recovery_ms=(shown[0][4] - int(drops[0][0])) / 1000)


if __name__ == "__main__":
    print(json.dumps(verify(Path(sys.argv[1]))))
