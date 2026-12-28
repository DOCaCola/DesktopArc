# SPDX-License-Identifier: MPL-2.0
"""Decode all frames after the hardware encoder and capture copies have stopped."""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import tempfile


def expected(index):
    r, g, b = [224 if index & bit else 32 for bit in (1, 2, 4)]
    y = 0.2126 * r + 0.7152 * g + 0.0722 * b
    return (16 + 219 * y / 255, 128 + 112 * (b - y) / (255 * (1 - 0.0722)),
            128 + 112 * (r - y) / (255 * (1 - 0.2126)))


def compare(ffmpeg, path):
    raw = subprocess.check_output([
        ffmpeg, "-v", "error", "-xerror", "-threads", "2", "-i", path,
        "-pix_fmt", "yuv444p", "-f", "rawvideo", "-"
    ])
    plane = 640 * 384
    if len(raw) != 48 * 3 * plane:
        raise ValueError(f"{path.name} has an unexpected decoded size of {len(raw)}")
    worst = 0
    for frame in range(48):
        for bar in range(8):
            # Sample inside each bar to exclude ringing at edges.
            for component, target in enumerate(expected((frame + bar) % 8)):
                start = (frame * 3 + component) * plane + bar * 80 + 40
                for row in range(16, 384, 32):
                    value = raw[start + row * 640]
                    error = abs(value - target)
                    worst = max(worst, error)
                    if error > 12:
                        raise ValueError(f"{path.name} frame {frame} bar {bar} row {row} component "
                                         f"{component} expected {target:.1f}, got {value}")
    print(f"{path.name} 48 decoded frames matched, maximum deviation {worst:.1f}")


def main():
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        print("FFmpeg is required for the concurrent capture decode check")
        return 77
    with tempfile.TemporaryDirectory() as folder:
        result = subprocess.run([sys.argv[1], "--overlap"], env=dict(os.environ, ARC_HEVC_SAMPLES=folder))
        if result.returncode:
            return result.returncode
        files = sorted(Path(folder).glob("*.hevc"))
        if not files:
            raise ValueError("the encoder wrote no video")
        for path in files:
            compare(ffmpeg, path)
    return 0


if __name__ == "__main__":
    sys.exit(main())
