#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Check exact means and provenance with a tiny synthetic report."""
import copy
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

tools = Path(__file__).resolve().parents[1] / "tools"
sys.path.insert(0, str(tools))
import matrix


class MatrixTest(unittest.TestCase):
    def test_plans(self):
        # The emulator profile definitions supply the one-way propagation delay.
        lines = subprocess.check_output(
            ["bash", "-c", 'source "$1"; printf "%s\\n" "${profiles[@]}" "${standard_profiles[@]}"', "bash",
             str(tools / "profiles.sh")], text=True)
        profiles = {f[0]: f for f in (line.split("|") for line in lines.splitlines())}
        self.assertFalse(matrix.EXTENDED.keys() & matrix.PROFILES.keys())
        for suite, expected in matrix.SUITES.items():
            output = subprocess.check_output(
                [sys.executable, "-B", str(tools / "matrix.py"), "--plan", "--suite", suite], text=True)
            self.assertEqual(output.splitlines(), [f"{p} {n} {r}" for p, (n, r) in expected.items()])
            for key, (count, floor) in expected.items():
                profile = profiles[key]
                self.assertEqual(floor, int(profile[1]) * 2)
                noisy = key == "burst-loss" or key.startswith("wifi-") or float(profile[5]) or float(profile[6]) or profile[7] or profile[8]
                self.assertEqual(count, 20 if noisy else 5)

    def test_comparison(self):
        for suite in matrix.SUITES.values():
            groups = {}
            for key, (count, _) in suite.items():
                values = {name: {"n": count, "mean": 10.0} for name in matrix.metrics(key)}
                groups[key] = dict(reports=count, issues={},
                                   phases={phase: copy.deepcopy(values) for phase in matrix.PHASES})
            baseline = dict(policy=matrix.POLICY, reference=groups, limits=matrix.limits(groups, None, suite))
            self.assertTrue(matrix.compare(copy.deepcopy(groups), baseline, suite))
            first = next(iter(suite))
            for metric in matrix.metrics(first):
                candidate = copy.deepcopy(groups)
                delta = -1e-12 if metric in matrix.HIGHER else 1e-12
                candidate[first]["phases"]["video"][metric]["mean"] += delta
                self.assertFalse(matrix.compare(candidate, baseline, suite))
                self.assertEqual(candidate[first]["outside_or_missing"], [["video", metric]])
            bad = copy.deepcopy(groups)
            bad[first]["issues"]["run_failed"] = [1]
            self.assertFalse(matrix.compare(bad, baseline, suite))
            with self.assertRaises(ValueError):
                matrix.limits(bad, None, suite)
            with self.assertRaises(ValueError):
                matrix.limits(groups, None, {})
            baseline["limits"][first]["scroll"]["shown_fps"]["min"] = 0
            with self.assertRaises(ValueError):
                matrix.compare(groups, baseline, suite)

    def test_burst_recovery(self):
        with tempfile.TemporaryDirectory() as work:
            folder = Path(work)
            report = folder / "burst-loss-standard-1.json"
            log = report.with_suffix(".burst.log")
            sender = report.with_suffix(".send.log")
            receiver = report.with_suffix(".receive.log")
            phases = [{}, dict(activity="scroll"), {}, dict(activity="video")]
            for index in (1, 3):
                phases[index].update(frames_shown=4, shown_fps=4/12, seconds=12, interval_ms={"p99": 7, "mean": 7},
                                     screen_age_ms={"mean": 12, "p95": 15}, frozen_ms=0)
            report.write_text(json.dumps(dict(profile="burst-loss", scene="standard", phases=phases,
                                              seconds=[{"round_trip_ms": 25}] * 42)))
            for endpoint in ["send", "receive"]:
                report.with_suffix(f".udp-{endpoint}.after").touch()
            drops, tx, rx = ["ready\n"], ["frame_tx,0,0,0,100,1\n"], []
            for index, second in enumerate((9, 12, 15, 18, 27, 30, 33, 36)):
                at = second * 1000000
                phase = 1 if index < 4 else 3
                frame = second * 60
                for packet in range(2 << (index % 4)):
                    seq = (65535 + packet) % 65536
                    drops.append(f"drop,{index},{seq},{frame},{second * 90000},{at+packet}\n")
                # The affected frame may never arrive. The next complete
                # eligible frame still establishes when playback resumes.
                for n in (frame, frame+1):
                    tx.append(f"frame_tx,{n},{phase},{at-1},100,0\n")
                rx.append(f"frame_rx,{frame+1},{phase},{at-1},{at+10},{at+23000},100,1,0\n")
            sender.write_text("".join(tx))
            receiver.write_text("transport ready\n" + "".join(rx))

            def summary():
                return matrix.summarize(folder, "burst-loss", 1, 20)

            self.assertEqual(summary()["issues"], {"invalid_burst_evidence": [1]})
            log.write_text("".join(drops))
            measured = summary()
            self.assertFalse(measured["issues"])
            for phase in matrix.PHASES:
                for length in (2, 4, 8, 16):
                    self.assertEqual(measured["phases"][phase][f"recovery_{length}_ms"]["mean"], 23)
            receiver.write_text("")
            stock = summary()
            self.assertEqual(stock["issues"], {"no_frame_log": [1]})
            limits = matrix.limits({"burst-loss": stock}, {"burst-loss": measured}, {"burst-loss": (1, 20)})
            self.assertEqual(limits["burst-loss"]["video"]["recovery_16_ms"], {"max": 23})
            for bad in [rx[1:], rx[:-1], [rx[0].replace(",100,", ",99,")] + rx[1:],
                        [rx[0].replace(",1,0\n", ",0,0\n")] + rx[1:]]:
                receiver.write_text("".join(bad))
                self.assertIn("invalid_burst_evidence", summary()["issues"])
            receiver.write_text("".join(rx))
            for bad in [drops[:-1], drops[1:], drops + drops[-1:], [drops[0], drops[2], drops[1]] + drops[3:],
                        drops[:2] + [drops[2].replace("drop,0,0,", "drop,0,1,")] + drops[3:],
                        [line.replace(",810000,", ",720000,") for line in drops]]:
                log.write_text("".join(bad))
                self.assertIn("invalid_burst_evidence", summary()["issues"])

    def test_competing_traffic(self):
        origin = 1000000
        host = [f"load_offer,{origin},{origin}"]
        client = [f"load_accept,{origin},{origin + 10000}"]
        for seq in range(1, 801):
            at = origin + 1000000 + (seq-1)*50000 + 500
            client.append(f"load_input,{seq},{at}")
            host.append(f"load_host,{seq},{at+10000}")
            if seq % 2 and at < origin + 40100000:
                client.append(f"load_probe,{seq},{at}")
                host.append(f"load_reply,{at},{at+11000}")
                client.append(f"load_return,{at},{at+23000}")
        for i in range(1, 161):
            client.append(f"load_chunk,{i*65536},{origin+i*250000}")
        host.extend(["socket_frame,0,1,719999,100,1000100,3000100",
                     "socket_frame,1,3,2340000,4000100,5000100,7000100", "socket_end,2,2,0"])
        phases = [dict(seconds=duration, frames_sent=int(index in (1,3)))
                  for index, duration in enumerate((8,12,6,12,4))]
        host.append(f"load_cancel,{160*65536},{origin+40000000}")
        client.append(f"load_end,{160*65536},{origin+40100000}")
        with tempfile.TemporaryDirectory() as work:
            folder = Path(work)
            s = folder / "file-busy-standard-1.send.log"
            r = folder / "file-busy-standard-1.receive.log"
            def measure(tx, rx):
                s.write_text("\n".join(tx))
                r.write_text("\n".join(rx))
                return matrix.competition_metrics(s, r, phases)
            result = measure(host, client)
            for phase in matrix.PHASES:
                self.assertEqual(result[phase, "file_mbps"], 48*65536*8/12e6)
                for suffix in ("mean_ms", "p99_ms"):
                    self.assertEqual(result[phase, "input_"+suffix], 10)
                    self.assertEqual(result[phase, "scheduled_input_"+suffix], 10.5)
                    self.assertEqual(result[phase, "control_"+suffix], 23)
                    self.assertEqual(result[phase, "first_write_"+suffix], 1)
                    self.assertEqual(result[phase, "last_write_"+suffix], 3)
            # A keyframe can replace a frame, before its first write or after it.
            phases[3]["frames_sent"] = 2
            for writes in ("0,0", "4500100,0"):
                replaced = host[:-3] + [
                    f"socket_frame,1,3,2340000,4000100,{writes}",
                    "socket_frame,2,3,2341500,4000100,5000100,7000100", "socket_end,3,2,0", host[-1]]
                keyframe = ["frame_tx,2,3,1,1,1"]
                self.assertEqual(measure(keyframe + replaced, client), result)
                for bad in (replaced, ["frame_tx,1,3,1,1,1", "frame_tx,2,3,1,1,0"] + replaced,
                            keyframe + [x.replace("socket_end,3,2,0", "socket_end,3,3,0") for x in replaced]):
                    with self.assertRaises(ValueError):
                        measure(bad, client)
            phases[3]["frames_sent"] = 1
            for bad in (host[:-1], host[1:], host[:1]+host[2:], host+[host[-1]],
                        host[:-2]+host[-1:], host[:-3]+host[-2:],
                        [x.replace("socket_end,2,2,0","socket_end,2,2,1") for x in host],
                        [x.replace(",1000100,", ",99,") for x in host],
                        [x.replace("load_host,55,", "load_host,56,") for x in host]):
                with self.assertRaises(ValueError):
                    measure(bad, client)
            for bad in (client[:-1], client[1:], client[:2]+client[3:], client[:-2]+client[-1:],
                        [x.replace("load_chunk,65536,", "load_chunk,65535,") for x in client],
                        [x.replace("load_return,2000500,", "load_return,2000501,") for x in client],
                        [f"load_chunk,{i*65536},{origin+2000000}" for i in range(1,161)]
                        + [x for x in client if not x.startswith("load_chunk,")]):
                with self.assertRaises(ValueError):
                    measure(host, bad)

    def test_emulator_evidence(self):
        traffic = "local 1 connected to 2\n" + "".join(
            f"[  6]  {i}.00-{i+1}.00 sec 128 KBytes 1.05 Mbits/sec\n" for i in range(42))
        for key, issue, suffix, evidence in [
            ("wifi-powersave", "missing_power_save", ".powersave.log", "ready\n"),
            ("vpn-busy", "missing_cross_traffic", ".cross-server.log", "connected 1 Mbits/sec\n"),
        ]:
            with tempfile.TemporaryDirectory() as work:
                root = Path(work)
                path = root / f"{key}-standard-1.json"
                phases = [{}, dict(activity="scroll"), {}, dict(activity="video")]
                for i in [1, 3]:
                    phases[i].update(frames_shown=3, shown_fps=3/12, seconds=12, interval_ms={"p99": 7, "mean": 7},
                                     screen_age_ms={"mean": 12, "p95": 15}, frozen_ms=0)
                path.write_text(json.dumps(dict(profile=key, scene="standard", phases=phases,
                                               seconds=[{"round_trip_ms": 25}] * 42)))
                for endpoint in ["send", "receive"]:
                    path.with_suffix(f".udp-{endpoint}.after").touch()
                # The picture freezes 14 ms into each phase. Late frames of a phase arrive after its end.
                path.with_suffix(".send.log").write_text("frame_tx,0,0,5000,100,1\n")
                path.with_suffix(".receive.log").write_text("".join(
                    f"frame_rx,{seq},{index},0,{second * 1000000 + 5000 + at},1,100,0,0\n"
                    for index, _, second in matrix.MOTION
                    for seq, at in ((1, 7000), (2, 14000), (3, 12000001))))
                result = matrix.summarize(root, key, 1, 18)
                self.assertEqual(result["issues"], {issue: [1]})
                path.with_suffix(suffix).write_text(evidence)
                self.assertEqual(matrix.summarize(root, key, 1, 18)["issues"], {issue: [1]})
                if key == "wifi-powersave":
                    radio = path.with_suffix(suffix)
                    valid = "ready\nwake_ms 54.32 100000\ndraining 3 120000\ndrained 3 154321\n"
                    for bad in (valid.split("drained")[0], valid + "error: packet verdict\n",
                                valid.replace("drained 3", "drained 0"), valid.replace("154321", "1"),
                                valid.replace("54.32 ", "0 "), valid.replace("wake_ms", "invalid")):
                        radio.write_text(bad)
                        self.assertFalse(matrix.radio_active(radio))
                    radio.write_text(valid)
                else:
                    path.with_suffix(suffix).write_text(traffic)
                    receive = path.with_suffix(".cross.log")
                    for bad in (traffic[:300], traffic.replace("12.00-13.00", "12.30-13.00"),
                                traffic.replace("128 KBytes", "0 Bytes")):
                        receive.write_text(bad)
                        self.assertEqual(matrix.summarize(root, key, 1, 18)["issues"], {issue: [1]})
                    receive.write_text(traffic)
                report = matrix.summarize(root, key, 1, 18)
                self.assertFalse(report["issues"])
                for phase in matrix.PHASES:
                    self.assertEqual(report["phases"][phase]["frozen_ms"]["mean"], 11986)
                    self.assertEqual(report["phases"][phase]["interval_p99_ms"]["mean"], 11986)


if __name__ == "__main__":
    unittest.main()
