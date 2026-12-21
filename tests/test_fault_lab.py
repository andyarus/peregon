"""T-24, T-25. Контрольные примеры для экспорта и сверки наблюдений."""

import csv
import io
import json
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from copy import deepcopy
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from threading import Thread
from unittest.mock import Mock, patch

from tools import fault_lab as lab


def snapshot(frame=None):
    count = 0 if frame is None else frame + 1
    interval = 100 if count >= 2 else None
    return dict(
        revision=count, session=38, frame=frame,
        connection="waiting" if frame is None else "live",
        age_ms=None if frame is None else 0,
        readings=None if frame is None else dict(
            speed_tenths_kmh=420, speed_limit_kmh=60, effort_percent=0, pressure_kpa=480,
            voltage_v=3100, distance_m=frame, doors_open=False),
        alarms=dict(doors="inactive", speed="inactive"), accepted_frames=count,
        rejected=dict(length=0, signature=0, version=0, flags=0, crc=0, range=0,
                      session=0, duplicate=0, old_or_ambiguous=0),
        discarded_after_pause=0, source_errors=0, discarded_after_error=0,
        input_fault=False, unsaved_events=0, sqlite="ready",
        quality=dict(gaps=0, gaps_saturated=False, intervals=max(0, count - 1),
                     min_ms=interval, max_ms=interval, last_ms=interval,
                     recent_ms=[100] * min(32, max(0, count - 1)), outages=0, recoveries=0,
                     last_outage_ms=None, last_lost_frame=None, last_restored_frame=None))


class Export(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.directory = Path(work.name)
        self.requests = []
        owner = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_GET(self):
                owner.requests.append(self.path)
                self.send_response(200)
                self.end_headers()
                self.wfile.write(json.dumps(owner.data).encode())

        server = HTTPServer(("127.0.0.1", 0), Handler)
        self.addCleanup(server.server_close)
        worker = Thread(target=server.serve_forever, args=(0.01,))
        worker.start()
        self.addCleanup(worker.join)
        self.addCleanup(server.shutdown)
        self.args = ["--export-port", str(server.server_port), "--output", str(self.directory)]

    def test_one_request_both_formats(self):
        waiting, live = snapshot(), snapshot(40)
        live["quality"].update(gaps=6442450938, min_ms=0, max_ms=1500, last_ms=31,
                               recent_ms=list(range(32)), outages=1, recoveries=1,
                               last_outage_ms=0, last_lost_frame=0, last_restored_frame=1)
        for self.data in (waiting, live):
            self.requests.clear()
            self.assertEqual(lab.main(self.args), 0)
            self.assertEqual(self.requests, ["/api/v1/quality"])
            path = self.directory / "quality.json"
            self.assertEqual(json.loads(path.read_text(encoding="utf-8")), self.data)
            with path.with_suffix(".csv").open(encoding="utf-8", newline="") as source:
                row, = csv.DictReader(source)
            expected = {}
            for key, value in self.data.items():
                if isinstance(value, dict):
                    expected.update({f"{key}.{k}": v for k, v in value.items()})
                else:
                    expected[key] = value
            self.assertEqual({k: json.loads(v) for k, v in row.items()}, expected)

    def test_missing_snapshot_and_failed_write(self):
        with redirect_stderr(io.StringIO()):
            for self.data in ({}, {"revision": 0, "quality": {"recent_ms": []}}):
                self.assertNotEqual(lab.main(self.args), 0)
                self.assertFalse((self.directory / "quality.json").exists())
            self.data = snapshot()
            (self.directory / "quality.csv").mkdir()
            self.assertNotEqual(lab.main(self.args), 0)


class Profiles(unittest.TestCase):
    def test_repeatable_plan_and_exact_gaps(self):
        plan = lab.make_plan(38)
        self.assertEqual(set(plan), {"normal", "fast", "loss-1", "loss-5", "loss-10", "loss-30",
                                     "jitter", "crc", "duplicates", "reorder", "outage",
                                     "foreign", "restart", "crc-stream"})
        self.assertEqual(plan, lab.make_plan(38))
        self.assertNotEqual(plan["jitter"], lab.make_plan(39)["jitter"])
        for gaps in (1, 5, 10, 30):
            steps = plan[f"loss-{gaps}"][1:]  # первая точка до начала передачи
            numbers = [step["frame"] for step in steps]
            self.assertEqual(numbers, sorted(set(numbers)))
            self.assertEqual((numbers[0], numbers[-1], len(numbers)), (0, 101, 102 - gaps))
            self.assertEqual(steps[-1]["expected"]["quality"]["gaps"], gaps)
        self.assertNotEqual(plan["foreign"][-1]["expected"]["session"],
                            plan["restart"][0]["expected"]["session"])
        self.assertEqual(sum(s["corrupt_crc"] for s in plan["crc-stream"]), 32)

    def test_detect_wrong_frame_before_next_send(self):
        step = lab.make_plan(38)["normal"][1]
        samples = [dict(sent_ns=None, observed_ns=0)]
        wrong = dict(snapshot(0), frame=9)
        panel, udp = Mock(), Mock()
        panel.poll.return_value = None
        udp.sendto.return_value = 24
        with patch.object(lab, "read_snapshot", return_value=wrong), self.assertRaises(ValueError):
            lab.observe(step, samples, panel, udp, 1, 2)
        self.assertEqual(samples[-1]["status"], wrong)

    def test_crc_rejection_cannot_reset_age(self):
        steps = lab.make_plan(38)["crc"][:3]
        refused = snapshot(0)
        refused.update(age_ms=20, revision=2)
        refused["rejected"]["crc"] = 1
        samples = [dict(sent_ns=None, observed_ns=0, status=snapshot()),
                   dict(sent_ns=lab.MS, observed_ns=2 * lab.MS, status=snapshot(0)),
                   dict(sent_ns=21 * lab.MS, observed_ns=22 * lab.MS, status=refused)]
        lab.verify("crc", steps, samples)
        refused["age_ms"] = 0
        with self.assertRaises(ValueError):
            lab.verify("crc", steps, samples)

    def test_substituted_result_or_incomplete_observations(self):
        steps = lab.make_plan(38)["normal"]
        samples = [dict(sent_ns=None, observed_ns=0, status=snapshot())]
        for i in range(len(steps) - 1):
            sent = (i + 1) * 100_000_000
            samples.append(dict(sent_ns=sent, observed_ns=sent + 1_000_000, status=snapshot(i)))
        lab.verify("normal", steps, samples)
        for broken in ([], samples[:-1], samples[:1] + samples):
            with self.assertRaises(ValueError):
                lab.verify("normal", steps, broken)
        for keys, wrong in [(("age_ms",), True), (("age_ms",), 1499),
                            (("frame",), 99), (("session",), 39), (("accepted_frames",), 1),
                            (("rejected", "crc"), 1), (("quality", "gaps"), 1),
                            (("quality", "recent_ms"), [99]), (("quality", "last_ms"), 42),
                            (("connection",), "lost"), (("readings", "distance_m"), 17)]:
            bad = deepcopy(samples)
            where = bad[3]["status"]
            if len(keys) == 2:
                where = where[keys[0]]
            where[keys[-1]] = wrong
            with self.subTest(keys=keys), self.assertRaises(ValueError):
                lab.verify("normal", steps, bad)
        bad = deepcopy(samples)
        bad[2]["observed_ns"] = bad[3]["sent_ns"] + 1
        with self.assertRaises(ValueError):
            lab.verify("normal", steps, bad)

    def test_actual_timing(self):
        for name, times in [("fast", [0, 110, 220]), ("jitter", [0, 100, 200])]:
            with self.subTest(name=name), self.assertRaises(ValueError):
                lab.check_timing(name, times)

    def test_failed_launch_has_no_success_verdict(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory)
            args = ["--panel", str(output / "missing"), "--output", directory, "--seed", "38"]
            with redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
                self.assertNotEqual(lab.main(args), 0)
            report = json.loads((output / "results.json").read_text(encoding="utf-8"))
            self.assertFalse(report["passed"])
            self.assertTrue(report["cases"])
            self.assertTrue(all(not case["passed"] and case["error"] for case in report["cases"]))
            self.assertTrue((output / "results.csv").is_file())
            self.assertTrue((output / "plan.json").is_file())

    def test_interruption_keeps_completed_results(self):
        with tempfile.TemporaryDirectory() as directory, redirect_stdout(io.StringIO()):
            output = Path(directory)
            summary = output / "results.csv"
            summary.write_text("name,passed\nnormal,True\n", encoding="utf-8")
            with patch.object(lab, "exercise", side_effect=[ValueError("CRC"), KeyboardInterrupt]):
                with self.assertRaises(KeyboardInterrupt):
                    lab.run("panel", 38, output)
            report = json.loads((output / "results.json").read_text(encoding="utf-8"))
            self.assertFalse(report["passed"])
            self.assertEqual(len(report["cases"]), len(lab.make_plan(38)))
            self.assertIn("CRC", report["cases"][0]["error"])
            self.assertFalse(report["cases"][1]["passed"])
            with summary.open(encoding="utf-8", newline="") as source:
                rows = list(csv.DictReader(source))
            self.assertEqual(len(rows), len(report["cases"]))
            self.assertTrue(all(row["passed"] == "False" for row in rows))


if __name__ == "__main__":
    unittest.main()
