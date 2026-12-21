"""T-27. Negative controls for the independent sender and HTTP observations."""

from dataclasses import replace
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from tools import soak


def snapshot(number):
    return dict(session=7, frame=number or None, accepted_frames=number,
                connection="live" if number else "waiting",
                sqlite="ready", input_fault=False, unsaved_events=0,
                discarded_after_error=0, discarded_after_pause=0, source_errors=0,
                rejected=dict.fromkeys(soak.REJECTIONS.split(), 0))


class SoakTest(unittest.TestCase):
    def test_only_previous_clean_snapshot_may_be_retried(self):
        with patch.object(soak, "status", side_effect=[snapshot(0), snapshot(1)]), \
                patch.object(soak.time, "monotonic_ns", return_value=10):
            self.assertEqual(soak.observe(1234, 7, 1, 20), (snapshot(1), 10))
        for change in (dict(session=8), dict(frame=True), dict(accepted_frames=True),
                       dict(accepted_frames=0), dict(connection="lost"), dict(source_errors=1),
                       dict(discarded_after_pause=1), dict(discarded_after_error=1),
                       dict(input_fault=True), dict(unsaved_events=1), dict(sqlite="error"),
                       dict(rejected={}), dict(rejected=dict(snapshot(1)["rejected"], crc=1))):
            with self.subTest(change=change), self.assertRaises(ValueError):
                soak.verify_status(dict(snapshot(1), **change), 7, 1)
        with patch.object(soak, "status", return_value=dict(snapshot(1), connection="lost")), \
                self.assertRaises(ValueError):
            soak.observe(1234, 7, 2, soak.time.monotonic_ns() + 500_000_000)

    def test_late_match_cannot_pass(self):
        with patch.object(soak, "status", return_value=snapshot(1)), \
                patch.object(soak.time, "monotonic_ns", side_effect=[19, 21]), \
                self.assertRaisesRegex(ValueError, "timeout"):
            soak.observe(1234, 7, 1, 20)

    def test_persisted_connection_and_no_unplanned_events(self):
        first = ("1", 7, 1, 0)
        soak.verify_events([first], 7)
        for rows in ([], [("1", 8, 1, 0)], [("1", 7, 2, 0)], [first, ("2", 7, 5, 1)]):
            with self.subTest(rows=rows), self.assertRaises(ValueError):
                soak.verify_events(rows, 7)

    def setUp(self):
        self.samples = []
        for i in range(10):
            sent = 1_000_000_000 + i * 100_000_000
            self.samples.append(soak.Sample(i + 1, sent, sent + 50, sent + (10 - i) * 1_000_000,
                                            100 + i, 0.01 * (i + 1)))

    def test_complete_sample_and_nearest_rank(self):
        result = soak.summarize(self.samples, 1, 2_000_000_000)
        self.assertEqual(result["latency_ms"], {"p50": 5, "p95": 10, "p99": 10})
        self.assertEqual(result["samples"], 10)
        self.assertEqual(result["rss_peak_bytes"], 109)
        self.assertEqual(result["rate_hz"], 10)
        self.assertEqual(result["max_schedule_slip_ms"], 0)

    def test_every_position_and_timestamp_is_required(self):
        rows = self.samples
        for invalid in ([], rows[:-1], rows[:1] + rows[:1] + rows[2:],
                        [replace(rows[0], observed_ns=rows[1].sent_ns), *rows[1:]],
                        [*rows[:-1], replace(rows[-1], observed_ns=rows[-1].sent_ns)]):
            with self.subTest(rows=len(invalid)), self.assertRaises(ValueError):
                soak.summarize(invalid, 1, 2_000_000_000)
        with self.assertRaises(ValueError):
            soak.summarize(rows, 1, 1_999_999_999)

    def test_schedule_does_not_drift_with_sender(self):
        rows = self.samples
        last = rows[-1]
        for slip in (500_000_000, 500_000_001):
            rows[-1] = replace(last, sent_ns=last.sent_ns + slip, done_ns=last.done_ns + slip,
                               observed_ns=last.observed_ns + slip)
            if slip == 500_000_000:
                self.assertEqual(soak.summarize(rows, 1, 2_500_000_000)["max_schedule_slip_ms"], 500)
            else:
                with self.assertRaises(ValueError):
                    soak.summarize(rows, 1, 2_500_000_000)

    def test_failed_launch_records_failure(self):
        with TemporaryDirectory() as output:
            result = soak.main(["--panel", str(Path(output) / "missing"), "--output", output,
                                "--seconds", "1"])
            self.assertNotEqual(result, 0)
            report = json.loads((Path(output) / "report.json").read_text())
            self.assertEqual(report["verdict"], "failed")
            self.assertTrue(report["error"])
            self.assertEqual(report["mode"], "smoke")


if __name__ == "__main__":
    unittest.main()
