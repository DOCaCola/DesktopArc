#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""A complete trace and invalid pairs for the media delivery scorer."""
import csv
from pathlib import Path
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import media_load as load


class Delivery(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)
        self.host, self.viewer = [], []
        for track, rate in enumerate((60, 60, 60, 100, 100)):
            for sample in range(rate):
                due = 1_000_000_000 + sample * 1_000_000_000 // rate
                header = [track, sample, 100, due]
                tx = header + [due + 100_000, due + 300_000, due + 400_000, 0]
                rx = header + [0, 0, 0, due + 1_000_000]
                self.host.append(rx if track == 4 else tx)
                self.viewer.append(tx if track == 4 else rx)

    def evaluate(self):
        for name, rows in (("host", self.host), ("viewer", self.viewer)):
            with (self.folder / f"{name}.csv").open("w", newline="") as stream:
                writer = csv.writer(stream)
                writer.writerow(load.FIELDS)
                writer.writerows(rows)
        return load.measure(self.folder, 1)

    def test_delivery(self):
        result = self.evaluate()
        self.assertEqual(sum(map(len, result.values())), 66)
        for stream in load.TRACKS:
            self.assertAlmostEqual(result[stream]["schedule_mean_ms"], 1.)
            self.assertAlmostEqual(result[stream]["transport_p99_ms"], .9)
            self.assertAlmostEqual(result[stream]["first_write_mean_ms"], .2)
            self.assertAlmostEqual(result[stream]["last_write_p99_ms"], .3)
        self.assertEqual(result["hevc"]["units_per_second"], 60)
        self.assertEqual(result["microphone"]["units_per_second"], 100)
        self.assertGreater(result["h264"]["age_p95_ms"], 10)

    def test_missing_return(self):
        self.host[-1][-1] = 0
        with self.assertRaises(ValueError):
            self.evaluate()

    def test_duplicate(self):
        self.viewer.append(self.viewer[0])
        with self.assertRaises(ValueError):
            self.evaluate()

    def test_missing_write(self):
        self.host[0][6] = 0
        with self.assertRaises(ValueError):
            self.evaluate()

    def test_reordered(self):
        self.viewer[1][-1] = self.viewer[0][-1] - 1
        with self.assertRaises(ValueError):
            self.evaluate()

    def test_audio_shares_clock_tick(self):
        for rows, track in ((self.viewer, 3), (self.host, 4)):
            first, second = [row for row in rows if row[0] == track][:2]
            first[-1] = second[-1]
        scores = self.evaluate()
        for name in ("sound", "microphone"):
            self.assertEqual(scores[name]["units_per_second"], 100)
            self.assertAlmostEqual(scores[name]["schedule_mean_ms"], 1.1)

    def test_audio_clock_decreases(self):
        first, second = [row for row in self.viewer if row[0] == 3][:2]
        first[-1] = second[-1] + 1
        with self.assertRaises(ValueError):
            self.evaluate()

    def test_video_order_ambiguous(self):
        self.viewer[0][-1] = self.viewer[1][-1]
        with self.assertRaises(ValueError):
            self.evaluate()

    def test_unmatched_bytes(self):
        self.host[1][2] += 1
        with self.assertRaises(ValueError):
            self.evaluate()

    def test_comparison(self):
        ref = {"av1.useful_mbps": {"n": 20, "mean": 5.},
               "sound.transport_p99_ms": {"n": 20, "mean": 3.}}
        new = {"av1.useful_mbps": {"n": 20, "mean": 6.},
               "sound.transport_p99_ms": {"n": 20, "mean": 3.00000001}}
        results = load.compare(ref, new)
        self.assertTrue(results["av1.useful_mbps"]["met"])
        self.assertFalse(results["sound.transport_p99_ms"]["met"])
        new["sound.transport_p99_ms"]["n"] = 19
        with self.assertRaises(ValueError):
            load.compare(ref, new)


if __name__ == "__main__":
    unittest.main()
