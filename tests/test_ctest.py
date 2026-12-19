import unittest
import xml.etree.ElementTree as ET

from tools.run_tests import verify


class CTestReportTest(unittest.TestCase):
    def setUp(self):
        self.suite = ET.Element("testsuite", tests="23")
        for name in ("decoder.frame_crc", "model.startup", "model.events", "input.dispatcher", "input.fields",
                     "simulator.protocol", "input.udp", "input.loop", "input.acceptance",
                     "history.view", "history.store", "history.worker", "panel.history", "http.server",
                     "probe.calibration", "panel.layout", "panel.frames",
                     "panel.cards", "probe.outage", "simulator.acceptance", "panel.startup",
                     "panel.services", "panel.selection"):
            ET.SubElement(self.suite, "testcase", name=name, status="run")

    def test_core_only(self):
        verify(self.suite, core_only=False, full=True)
        for case in list(self.suite):
            if case.get("name") in {"simulator.acceptance", "probe.outage", "panel.services", "panel.selection",
                                     "panel.cards", "panel.startup", "panel.history", "http.server",
                                     "probe.calibration", "panel.layout", "panel.frames",
                                     "input.udp", "input.loop", "input.acceptance", "history.store", "history.worker"}:
                self.suite.remove(case)
        self.suite.set("tests", "7")
        verify(self.suite, core_only=True, full=True)
        with self.assertRaises(ValueError):
            verify(self.suite, core_only=False, full=True)

    def test_fast_may_exclude_acceptance(self):
        for name in ("simulator.acceptance", "probe.outage", "panel.services", "panel.selection"):
            self.suite.remove(self.suite.find(f"testcase[@name='{name}']"))
        self.suite.set("tests", "19")
        verify(self.suite, core_only=False, full=False)
        with self.assertRaises(ValueError):
            verify(self.suite, core_only=False, full=True)

    def test_missing_integration(self):
        for name in ("simulator.acceptance", "probe.outage", "panel.services", "panel.selection"):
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
        self.suite.set("tests", "24")
        with self.assertRaises(ValueError):
            verify(self.suite, core_only=False, full=True)
        ET.SubElement(self.suite, "testcase", name="model.startup", status="run")
        with self.assertRaises(ValueError):
            verify(self.suite, core_only=False, full=True)

    def test_missing_required_test(self):
        for name in ("model.events", "input.dispatcher", "input.fields", "input.udp", "input.loop", "input.acceptance", "panel.cards",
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
