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


class Polling(unittest.TestCase):
    def setUp(self):
        self.now = 0
        self.panel, self.udp = Mock(), Mock()
        self.panel.poll.return_value = None
        self.udp.sendto.return_value = 24
        self.plan = lab.make_plan(38)
        reader_patch = patch.object(lab, "read_snapshot")
        clock_patch = patch.object(lab, "time")
        self.addCleanup(reader_patch.stop)
        self.addCleanup(clock_patch.stop)
        self.reader = reader_patch.start()
        clock = clock_patch.start()
        clock.perf_counter_ns.side_effect = lambda: self.now
        clock.sleep.side_effect = self.sleep

    def sleep(self, seconds):
        self.now += round(seconds * 1e9)

    def observe(self, step, samples):
        lab.observe(step, samples, self.panel, self.udp, 1, 2)

    def test_normal_cannot_replace_bad_reply_with_retry(self):
        steps = self.plan["normal"]
        replies = [snapshot(step["frame"]) for step in steps]
        wrong = dict(snapshot(4), frame=999, connection="lost")
        replies.insert(5, wrong)
        self.reader.side_effect = replies
        samples = []
        with self.assertRaises(ValueError):
            for step in steps:
                self.observe(step, samples)
            lab.verify("normal", steps, samples)
        self.assertEqual(samples[-1]["status"], wrong)
        self.assertEqual(self.reader.call_count, 6)
        self.assertEqual(self.udp.sendto.call_count, 5)

    def test_changed_rejection_cannot_wait_for_another_connection_state(self):
        for name in ("crc", "duplicates", "foreign"):
            with self.subTest(name=name):
                _, first, rejected, *_ = self.plan[name]
                prior = dict(snapshot(0), frame=first["frame"])
                prior["readings"]["distance_m"] = first["frame"]
                reply = dict(prior, age_ms=20, revision=2, rejected=rejected["expected"]["rejected"])
                wrong = dict(reply, connection="lost")
                self.reader.side_effect = [prior, wrong, reply]
                samples = [dict(sent_ns=0, observed_ns=0, status=prior)]
                with self.assertRaises(ValueError):
                    self.observe(rejected, samples)
                self.assertEqual(samples[-1]["status"], wrong)

    def test_only_previous_snapshot_can_be_polled_again(self):
        prior = snapshot(3)
        for changes in (dict(frame=999), dict(session=39), dict(accepted_frames=3),
                        dict(readings=None), dict(quality=dict(prior["quality"], gaps=1)),
                        dict(accepted_frames=4.0), dict(revision=3), dict(age_ms=1),
                        dict(revision=5), dict(revision=5, age_ms=True), dict(revision=5, age_ms=1500)):
            with self.subTest(changes=changes):
                wrong = dict(prior, **changes)
                self.reader.side_effect = [wrong, dict(snapshot(4), revision=6)]
                samples = [dict(sent_ns=0, observed_ns=0, status=prior)]
                with self.assertRaises(ValueError):
                    self.observe(self.plan["normal"][5], samples)
                self.assertEqual(samples[-1]["status"], wrong)

    def test_outage_permits_timer_ticks_and_repeated_publications(self):
        ticks = [dict(snapshot(1), age_ms=i * 25, revision=2 + i) for i in range(60)]
        lost = dict(snapshot(1), age_ms=1500, revision=62, connection="lost", readings=None)
        lost["quality"].update(outages=1, last_lost_frame=1)
        resumed = dict(snapshot(2), revision=63)
        resumed["quality"].update(last_ms=1600, max_ms=1600, recent_ms=[100, 1600], outages=1,
                                  recoveries=1, last_outage_ms=100, last_lost_frame=1,
                                  last_restored_frame=2)
        self.reader.side_effect = [*ticks, lost, lost, resumed]
        samples = [dict(sent_ns=0, observed_ns=0, status=snapshot(1))]
        self.observe(self.plan["outage"][3], samples)
        self.assertEqual(samples[-1]["status"], lost)
        self.observe(self.plan["outage"][4], samples)
        self.assertEqual(samples[-1]["status"]["frame"], 2)
        self.assertEqual(self.udp.sendto.call_count, 1)

    def test_next_interval_respects_last_tick_and_observation_time(self):
        for interval, age, valid in [(100, 0, False), (105, 10, False), (105, 5, True)]:
            with self.subTest(interval=interval, age=age):
                self.now = 400 * lab.MS
                prior = snapshot(3)
                tick = dict(prior, age_ms=105, revision=5)
                new = dict(snapshot(4), age_ms=age, revision=6)
                new["quality"].update(last_ms=interval, max_ms=interval,
                                      recent_ms=[100, 100, 100, interval])
                self.reader.side_effect = [prior, tick, new]
                samples = [dict(sent_ns=self.now, observed_ns=self.now, status=prior)]
                if valid:
                    self.observe(self.plan["normal"][5], samples)
                else:
                    with self.assertRaises(ValueError):
                        self.observe(self.plan["normal"][5], samples)
                self.assertEqual(samples[-1]["status"], new)
                self.assertEqual(samples[-1]["observed_ns"], 510 * lab.MS)

    def test_age_of_new_revision_respects_previous_request_start(self):
        # №0 отправлен в 101 мс и виден к 102 мс. Первый GET после
        # отправки №1 начат в 201 мс. Он ещё может вернуть старую публикацию.
        steps = self.plan["normal"][:3]
        for ages, interval, valid in [([25, 50, 75], 118, False),
                                      ([25, 98], 111, False),
                                      ([25, 99], 111, True),
                                      ([25, 25, 25], 100, False),
                                      ([25, 25, 25], 118, True)]:
            with self.subTest(ages=ages, interval=interval):
                self.now = 0
                final = dict(snapshot(1), revision=2 + len(set(ages)))
                final["quality"].update(last_ms=interval, min_ms=interval, max_ms=interval,
                                        recent_ms=[interval])
                ticks = [dict(snapshot(0), age_ms=a, revision=2 + ages.index(a)) for a in ages]
                replies = iter([snapshot(), snapshot(0), *ticks, final])

                def read(port):
                    self.now += lab.MS
                    return next(replies)

                self.reader.side_effect = read
                samples = []
                for step in steps:
                    self.observe(step, samples)
                if valid:
                    lab.verify("normal", steps, samples)
                else:
                    with self.assertRaises(ValueError):
                        lab.verify("normal", steps, samples)

    def test_new_frame_cannot_precede_publication_of_the_last_tick(self):
        steps = self.plan["normal"][:3]
        for age in (13, 14):
            with self.subTest(age=age):
                self.now = 0
                tick = dict(snapshot(0), age_ms=25, revision=2)
                later = dict(snapshot(0), age_ms=105, revision=3)
                final = dict(snapshot(1), age_ms=age, revision=4)
                final["quality"].update(last_ms=105, min_ms=105, max_ms=105, recent_ms=[105])
                replies = iter([snapshot(), snapshot(0), tick, tick, later, final])

                def read(port):
                    reply = next(replies)
                    self.now += lab.MS if reply is not final else 3 * lab.MS // 2
                    return reply

                self.reader.side_effect = read
                samples = []
                for step in steps:
                    self.observe(step, samples)
                # Последний тик опубликован не раньше 207 мс.
                # Ответ в 220,5 мс допускает возраст нового кадра не более 13 мс.
                if age == 13:
                    lab.verify("normal", steps, samples)
                else:
                    with self.assertRaises(ValueError):
                        lab.verify("normal", steps, samples)

    def test_outage_cannot_hide_an_age_regression_between_ticks(self):
        prior = snapshot(1)
        tick = dict(prior, age_ms=25, revision=3)
        wrong = dict(prior, age_ms=20, revision=4)
        self.reader.side_effect = [prior, tick, wrong, dict(prior, connection="lost", revision=5)]
        samples = [dict(sent_ns=0, observed_ns=0, status=prior)]
        with self.assertRaises(ValueError):
            self.observe(self.plan["outage"][3], samples)
        self.assertEqual(samples[-1]["status"], wrong)


class Profiles(unittest.TestCase):
    def test_unplanned_outage_between_two_live_publications(self):
        steps = lab.make_plan(38)["crc"]
        refused = dict(snapshot(0), age_ms=800, revision=2)
        refused["rejected"]["crc"] = 1
        for interval in (1499, 1500, 1501):
            with self.subTest(interval=interval):
                final = dict(snapshot(1), frame=2, revision=3, rejected=refused["rejected"])
                final["readings"]["distance_m"] = 2
                final["quality"].update(gaps=1, min_ms=interval, max_ms=interval,
                                        last_ms=interval, recent_ms=[interval])
                samples = [dict(sent_ns=None, observed_ns=0, status=snapshot()),
                           dict(sent_ns=20 * lab.MS, observed_ns=20 * lab.MS, status=snapshot(0)),
                           dict(sent_ns=40 * lab.MS, observed_ns=820 * lab.MS, status=refused),
                           dict(sent_ns=820 * lab.MS, observed_ns=(20 + interval) * lab.MS,
                                status=final)]
                if interval == 1499:
                    lab.verify("crc", steps, samples)
                else:
                    with self.assertRaises(ValueError):
                        lab.verify("crc", steps, samples)

    def test_common_receipt_times_across_the_whole_run(self):
        steps = lab.make_plan(38)["normal"]
        samples = [dict(sent_ns=None, observed_ns=0, status=snapshot())]
        for i in range(11):
            sent = (i + 1) * 100 * lab.MS
            samples.append(dict(sent_ns=sent, observed_ns=sent + lab.MS, status=snapshot(i)))
        samples[1].update(observed_ns=110 * lab.MS)
        samples[1]["status"]["age_ms"] = 10
        lab.verify("normal", steps, samples)
        for ticks in ([[201 * lab.MS, 101]], [[199 * lab.MS, 99]], [[200 * lab.MS, 1500]]):
            bad = deepcopy(samples)
            bad[2]["ticks"] = ticks
            with self.subTest(ticks=ticks), self.assertRaises(ValueError):
                lab.verify("normal", steps, bad)
        for first, later in ((90, 100), (101, 101), (99, 99)):
            bad = deepcopy(samples)
            for i in range(1, 11):
                intervals = [first] + [later] * (i - 1)
                bad[i + 1]["status"]["quality"].update(
                    last_ms=intervals[-1], min_ms=min(intervals),
                    max_ms=max(intervals), recent_ms=intervals)
            with self.subTest(first=first, later=later), self.assertRaises(ValueError):
                lab.verify("normal", steps, bad)

    def test_refusal_uses_the_original_receipt_time(self):
        steps = lab.make_plan(38)["crc"][:3]
        refused = dict(snapshot(0), age_ms=20, revision=2)
        refused["rejected"]["crc"] = 1
        samples = [dict(sent_ns=None, observed_ns=0, status=snapshot()),
                   dict(sent_ns=20 * lab.MS, observed_ns=30 * lab.MS,
                        status=dict(snapshot(0), age_ms=10)),
                   dict(sent_ns=40 * lab.MS, observed_ns=41 * lab.MS, status=refused)]
        lab.verify("crc", steps, samples)
        refused["age_ms"] = 10
        with self.assertRaises(ValueError):
            lab.verify("crc", steps, samples)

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
        samples = [dict(sent_ns=None, observed_ns=0, status=snapshot())]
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
        # The HTTP client saw another tick just before the next frame arrived.
        samples[3]["prior_age_ms"] = 100
        lab.verify("normal", steps, samples)
        for impossible in (True, -1, 101):
            bad = deepcopy(samples)
            bad[3]["prior_age_ms"] = impossible
            with self.subTest(prior_age=impossible), self.assertRaises(ValueError):
                lab.verify("normal", steps, bad)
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
