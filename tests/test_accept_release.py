"""Negative controls for the Release evidence collected in each job."""

import json
from pathlib import Path
import tempfile
import unittest

from tools.accept_release import commands, environment, validate


class Evidence(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.output = Path(directory.name)
        self.log = self.output / "observations.log"

    def check(self, name, data):
        self.log.write_text(data)
        validate(name, self.log, self.output)

    def test_windows_fonts(self):
        parent = {"SYSTEMROOT": "C:/Windows", "QT_QPA_PLATFORM": "offscreen"}
        result = environment(parent, "nt")
        self.assertEqual(Path(result["QT_QPA_FONTDIR"]), Path("C:/Windows/Fonts"))
        self.assertNotIn("QT_QPA_FONTDIR", parent)
        self.assertNotIn("QT_QPA_FONTDIR", environment({"SYSTEMROOT": "C:/Windows"}, "nt"))
        self.assertNotIn("QT_QPA_FONTDIR", environment({"QT_QPA_PLATFORM": "xcb"}, "posix"))

    def test_required_results(self):
        for group, count in (("instruments", 5), ("history", 4), ("services", 8)):
            cases = list(commands(group, self.output, self.output, True))
            self.assertEqual(len({name for name, _, _ in cases}), count)
            for name, _, _ in cases:
                with self.subTest(case=name), self.assertRaises((OSError, ValueError)):
                    self.check(name, "")

    def test_minute_and_outages(self):
        minute = "".join(f"frame,{i},0,0,0\n" for i in range(101, 701))
        minute += "received=600 timely=600 held=50 received_held=50 timely_held=50 pairs=49\n"
        minute += "http,requests=1200,slot_us=50000,latest_write_us=49999\n"
        self.check("load", minute)
        for bad in (minute.replace("49999", "50000"), minute.replace("1200", "1199"),
                    minute.split("http,")[0]):
            with self.assertRaises(ValueError):
                self.check("load", bad)
        with self.assertRaises(ValueError):
            self.check("load", minute.replace("received=600", "received=0"))
        with self.assertRaises(ValueError):
            self.check("dynamic", minute.replace("pairs=49", "pairs=39"))
        with self.assertRaises(ValueError):
            self.check("baseline", minute.replace("frame,103,", "frame,104,"))
        with self.assertRaises(ValueError):
            self.check("history", minute)
        outages = "".join(f"outage,{i},0\n" for i in range(1, 11)) + "outages=10 worst_us=1500000"
        def span(start):
            return ("http,requests=140,slot_us=50000,latest_write_us=1234\n"
                    f"coverage,first_us={start + 100},insert_us={start + 1100000},lost_us={start + 2720000},"
                    f"frame5_us={start + 4200000},restored_us={start + 4250000},"
                    f"release_us={start + 6100000},last_us={start + 6950000}\n")

        series = "".join(span(n * 8_000_000) for n in range(10))
        with self.assertRaises(ValueError):
            self.check("outages-load", series[len(span(0)):] + outages)
        outages = series + outages
        self.check("outages-load", outages)
        for bad in (outages.replace("outage,1,", "outage,2,"), outages.replace("140,", "120,", 1),
                    outages.replace("6950000", "6099999", 1), outages.replace("4250000", "6100000", 1),
                    outages.replace("2720000", "4200000", 1), outages.replace("1100000", "1100001", 1),
                    outages.replace("coverage,", "missing,", 1), outages.replace(span(8_000_000), span(0)),
                    outages.replace("6950000", "6899999", 1), outages.replace("6950000", "7000101", 1)):
            with self.assertRaises(ValueError):
                self.check("outages-load", bad)

    def test_dynamic_shutdown(self):
        minute = "".join(f"frame,{i},0,0,0\n" for i in range(101, 701))
        minute += "received=600 timely=600 held=50 received_held=50 timely_held=50 pairs=49\n"
        minute += "http,requests=1200,slot_us=50000,latest_write_us=11999\n"
        closing = ("shutdown,pending=158,queued=401,saved=401,elapsed_us=22910000,"
                   "expired=0,visible=0,http_running=0,done=1,unsaved=0,sqlite=ready\n")
        for name in ("dynamic", "dynamic-small"):
            self.check(name, closing + minute)
            with self.assertRaises(ValueError):
                self.check(name, closing + minute.replace("pairs=49", "pairs=39"))
            for bad in ("", closing * 2, closing.replace("401", "0"), closing.replace("158", "2"),
                        closing.replace("saved=401", "saved=400"), closing.replace("expired=0", "expired=1"),
                        closing.replace("22910000", "60000000"), closing.replace("unsaved=0", "unsaved=1"),
                        closing.replace("done=1", "done=0"), closing.replace("visible=0", "visible=1"),
                        closing.replace("http_running=0", "http_running=1")):
                with self.subTest(case=name, bad=bad), self.assertRaises(ValueError):
                    self.check(name, bad + minute)

    def test_services(self):
        with self.assertRaises(ValueError):
            self.check("ports", "default passed\ncustom passed\n")
        with self.assertRaises(ValueError):
            self.check("queue-rollback", "PASS queue rollback rows=258 unsaved=1")
        summary = "PASS queue rollback rows=257 unsaved=2"
        with self.assertRaises(ValueError):
            self.check("queue-rollback", summary)
        attempts = "".join(f"{n},{n+1},1,2,1,{int(n != 257)}\n" for n in range(259))
        self.check("queue-rollback", attempts + summary)

    def test_scenarios(self):
        (self.output / "scenarios").mkdir()
        path = self.output / "scenarios/results.json"
        results = []
        for name, steps, sent in (("demo", 600, 540), ("errors", 6, 6), ("disconnect", 50, 20),
                                  ("trip", 60, 60), ("overspeed", 50, 50), ("doors", 50, 50)):
            for _ in range(2):
                results.append(dict(scenario=name, steps=steps, sent=sent, session=1001 + len(results)))
        path.write_text(json.dumps(results))
        self.check("scenarios", "")
        results[1]["session"] = results[0]["session"]
        path.write_text(json.dumps(results))
        with self.assertRaises(ValueError):
            self.check("scenarios", "")
