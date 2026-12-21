import unittest
import xml.etree.ElementTree as ET

from tools.run_tests import verify


class CTestReportTest(unittest.TestCase):
    def setUp(self):
        self.suite = ET.Element("testsuite", tests="41")
        for name in ("decoder.frame_crc", "model.startup", "model.events", "input.dispatcher", "input.fields",
                     "simulator.protocol", "input.udp", "input.loop", "input.acceptance",
                     "history.view", "history.store", "history.worker", "panel.history", "http.server",
                     "probe.calibration", "panel.layout", "panel.frames",
                     "panel.cards", "probe.outage", "simulator.acceptance", "panel.startup",
                     "panel.services", "panel.selection", "fault.lab", "panel.quality",
                     "fault.validators", "soak.validators", "quality.Trip.OnlyAcceptedPairsAdvanceTheBaseline",
                     "quality.Trip.WrapHasNoGapAndZeroIsAnInterval", "quality.Trip.WideTotalsAndSaturation",
                     "quality.Trip.WindowEvictionPreservesRunExtrema",
                     "quality.Trip.RejectedPacketMayTriggerTimeoutButCannotRecover",
                     *(f"quality.Wire/Packet.RequiresWholeDatagram/{n}" for n in (0, 1, 22, 23, 24, 25)),
                     *(f"quality.Edge/Deadline.TimeoutPrecedesAdmission/{ms}" for ms in (1499, 1500, 1501))):
            ET.SubElement(self.suite, "testcase", name=name, status="run")

    def test_core_only(self):
        verify(self.suite, core_only=False, full=True)
        for case in list(self.suite):
            if case.get("name") in {"fault.lab", "panel.quality", "simulator.acceptance", "probe.outage", "panel.services", "panel.selection",
                                     "panel.cards", "panel.startup", "panel.history", "http.server",
                                     "probe.calibration", "panel.layout", "panel.frames",
                                     "input.udp", "input.loop", "input.acceptance", "history.store", "history.worker"}:
                self.suite.remove(case)
        self.suite.set("tests", "23")
        verify(self.suite, core_only=True, full=True)
        with self.assertRaises(ValueError):
            verify(self.suite, core_only=False, full=True)

    def test_fast_may_exclude_acceptance(self):
        for name in ("fault.lab", "simulator.acceptance", "probe.outage", "panel.services", "panel.selection"):
            self.suite.remove(self.suite.find(f"testcase[@name='{name}']"))
        self.suite.set("tests", "36")
        verify(self.suite, core_only=False, full=False)
        with self.assertRaises(ValueError):
            verify(self.suite, core_only=False, full=True)

    def test_missing_integration(self):
        for name in ("fault.lab", "simulator.acceptance", "probe.outage", "panel.services", "panel.selection"):
            suite = ET.fromstring(ET.tostring(self.suite))
            suite.remove(suite.find(f"testcase[@name='{name}']"))
            suite.set("tests", str(len(suite)))
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, name):
                verify(suite, core_only=False, full=True)

    def test_skipped_or_failed_among_passed(self):
        for status in ("disabled", "notrun", "fail"):
            with self.subTest(status=status), self.assertRaises(ValueError):
                self.suite[1].set("status", status)
                verify(self.suite, core_only=False, full=True)
        self.suite[1].set("status", "run")
        ET.SubElement(self.suite[1], "skipped")
        with self.assertRaises(ValueError):
            verify(self.suite, core_only=False, full=True)

    def test_partial_report_and_duplicate(self):
        self.suite.set("tests", "42")
        with self.assertRaises(ValueError):
            verify(self.suite, core_only=False, full=True)
        ET.SubElement(self.suite, "testcase", name="model.startup", status="run")
        with self.assertRaises(ValueError):
            verify(self.suite, core_only=False, full=True)

    def test_missing_required_test(self):
        for name in ("panel.quality", "quality.Edge/Deadline.TimeoutPrecedesAdmission/1500",
                     "quality.Trip.WideTotalsAndSaturation", "quality.Wire/Packet.RequiresWholeDatagram/24",
                     "fault.validators", "soak.validators", "model.events", "input.dispatcher", "input.fields", "input.udp", "input.loop", "input.acceptance", "panel.cards",
                     "history.view", "history.store", "history.worker", "panel.history", "http.server",
                     "probe.calibration", "panel.layout", "panel.frames"):
            suite = ET.fromstring(ET.tostring(self.suite))
            suite.remove(suite.find(f"testcase[@name='{name}']"))
            suite.set("tests", str(len(suite)))
            for full in (True, False):
                with self.subTest(name=name, full=full), self.assertRaisesRegex(ValueError, name):
                    verify(suite, core_only=False, full=full)
            if name in {"model.events", "input.dispatcher", "input.fields", "history.view"}:
                with self.subTest(name=name, core=True), self.assertRaisesRegex(ValueError, name):
                    verify(suite, core_only=True, full=True)


class LabCommandTest(unittest.TestCase):
    def test_complete_plan_and_clean_artifacts(self):
        from pathlib import Path
        from tools.check import plan
        for windows in (False, True):
            with self.subTest(windows=windows):
                out = Path("a directory")
                commands = dict(plan(out, 1800, 38, windows=windows))
                self.assertEqual(len(commands), 12)
                self.assertEqual(commands["soak"][-4:], ["--seconds", "1800", "--seed", "38"])
                self.assertEqual(commands["busy"][-1], "busy")
                self.assertIn("Release", commands["ctest"])
                self.assertTrue(commands["soak"][3].endswith("peregon.exe" if windows else "peregon"))

    def test_error_does_not_produce_pass(self):
        from tempfile import TemporaryDirectory
        from pathlib import Path
        from unittest.mock import patch
        import json
        from tools import check
        with TemporaryDirectory() as folder, patch.object(check.subprocess, "call", return_value=7):
            out = Path(folder) / "reports"
            with patch("builtins.print"):
                self.assertNotEqual(check.main(["--output", str(out)]), 0)
            data = json.loads((out / "summary.json").read_text(encoding="utf-8"))
            self.assertFalse(data["passed"])
            self.assertEqual(data["steps"], {"configure": 7})
