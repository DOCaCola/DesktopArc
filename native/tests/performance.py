#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Exercise the standard-scene comparison with complete synthetic runs."""
from pathlib import Path
import copy
import json
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import matrix


def series(folder, instrumented):
    folder.mkdir()
    for profile, (count, _) in matrix.PROFILES.items():
        for seed in range(1, count + 1):
            path = folder / f"{profile}-standard-{seed}.json"
            phases = []
            for name in ("idle", "scroll", "idle", "video", "idle"):
                phases.append(dict(activity=name, seconds=12, frames_shown=2, shown_fps=2/12,
                                   screen_age_ms=dict(mean=8, p95=12)))
            path.write_text(json.dumps(dict(profile=profile, scene="standard", phases=phases,
                                            seconds=[dict(round_trip_ms=250)]*42)))
            for role in ("send", "receive"):
                path.with_suffix(f".udp-{role}.after").write_text("ok")
            # Two pictures in each motion phase. The longest wait lies between them.
            pictures = [(index, second * 1000000 + at) for index, _, second in matrix.MOTION
                        for at in (3000000, 9000000 + seed * 1000)]
            path.with_suffix(".send.log").write_text("frame_tx,0,0,0,1024,1\n" if instrumented else "stock\n")
            path.with_suffix(".receive.log").write_text("".join(
                f"frame_rx,{seq},{index},1,{at},{at},1024,1,1\n" for seq, (index, at) in enumerate(pictures, 1))
                if instrumented else "stock\n")
            if profile == "cable-busy":
                for suffix in (".cross-server.log", ".cross.log"):
                    path.with_suffix(suffix).write_text("local 1 connected to 2\n" + "".join(
                        f"[  5] {i}.00-{i+1}.00 sec 128 KBytes 1.05 Mbits/sec\n" for i in range(42)))


class Parity(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        cls.root = Path(temp.name)
        cls.stock = cls.root / "stock"
        cls.measured = cls.root / "measured"
        series(cls.stock, False)
        series(cls.measured, True)
        cls.baseline = cls.root / "reference.json"
        subprocess.run([sys.executable, matrix.__file__, cls.stock, "--payload-reference", cls.measured,
                        "--freeze", cls.baseline], stdout=subprocess.DEVNULL, check=True)

    def setUp(self):
        self.reference = json.loads(self.baseline.read_text())
        self.candidate = copy.deepcopy(self.reference["payload_reference"])

    def test_profile_isolation(self):
        path = self.root / "lan.json"
        command = [sys.executable, matrix.__file__, "--profile", "lan"]
        subprocess.run([*command, self.stock, "--payload-reference", self.measured, "--freeze", path],
                       stdout=subprocess.DEVNULL, check=True)
        self.assertEqual(list(json.loads(path.read_text())["limits"]), ["lan"])
        subprocess.run([*command, self.measured, "--compare", path], stdout=subprocess.DEVNULL, check=True)
        with self.assertRaises(ValueError):
            matrix.compare(self.candidate, json.loads(path.read_text()))

    def test_exact_tie(self):
        self.assertTrue(matrix.compare(self.candidate, self.reference))
        subprocess.run([sys.executable, matrix.__file__, self.measured, "--compare", self.baseline],
                       stdout=subprocess.DEVNULL, check=True)

    def test_no_regression_allowance_or_offset(self):
        self.assertEqual(self.reference["limits"]["lan"]["scroll"]["interval_p99_ms"], {"max": 6003})
        for metric in matrix.METRICS:
            with self.subTest(metric=metric):
                data = copy.deepcopy(self.candidate)
                data["lan"]["phases"]["video"]["shown_fps"]["mean"] += 1
                info = data["long-240"]["phases"]["scroll"][metric]
                info["mean"] += -1e-10 if metric in matrix.HIGHER else 1e-10
                self.assertFalse(matrix.compare(data, self.reference))
                self.assertEqual(data["long-240"]["outside_or_missing"], [["scroll", metric]])

    def test_source_for_each_metric(self):
        stock = self.reference["reference"]
        measured = self.reference["payload_reference"]
        measured["lan"]["phases"]["scroll"]["shown_fps"]["mean"] = 0.1
        self.assertEqual(matrix.limits(stock, measured), self.reference["limits"])
        with self.assertRaises(ValueError):
            matrix.limits(stock)
        measured["lan"]["issues"]["run_failed"] = [2]
        with self.assertRaises(ValueError):
            matrix.limits(stock, measured)

    def test_incomplete_or_failed(self):
        self.candidate["lan"]["phases"]["scroll"]["interval_p99_ms"]["n"] -= 1
        self.assertFalse(matrix.compare(self.candidate, self.reference))
        marker = self.measured / "lan-standard-2.failed"
        marker.touch()
        self.addCleanup(marker.unlink)
        run = subprocess.run([sys.executable, matrix.__file__, self.measured, "--compare", self.baseline],
                             stdout=subprocess.PIPE)
        self.assertEqual(run.returncode, 1)
        self.assertEqual(json.loads(run.stdout)["lan"]["issues"]["run_failed"], [2])

    def test_edited_or_historical_limits(self):
        self.reference["limits"]["lan"]["scroll"]["shown_fps"]["min"] = 0
        with self.assertRaises(ValueError):
            matrix.compare(self.candidate, self.reference)
        del self.reference["policy"]
        with self.assertRaises(ValueError):
            matrix.compare(self.candidate, self.reference)


if __name__ == "__main__":
    unittest.main()
