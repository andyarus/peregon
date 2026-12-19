import unittest
import xml.etree.ElementTree as ET

from tools.run_tests import verify


class CTestReportTest(unittest.TestCase):
    def setUp(self):
        self.suite = ET.Element("testsuite", tests="5")
        for name in ("decoder.frame_crc", "model.startup", "simulator.protocol",
                     "simulator.acceptance", "panel.startup"):
            ET.SubElement(self.suite, "testcase", name=name, status="run")

    def test_core_only(self):
        verify(self.suite, core_only=False, full=True)
        for case in list(self.suite):
            if case.get("name") in {"simulator.acceptance", "panel.startup"}:
                self.suite.remove(case)
        self.suite.set("tests", "3")
        verify(self.suite, core_only=True, full=True)
        with self.assertRaises(ValueError):
            verify(self.suite, core_only=False, full=True)

    def test_fast_may_exclude_acceptance(self):
        self.suite.remove(self.suite[-2])
        self.suite.set("tests", "4")
        verify(self.suite, core_only=False, full=False)
        with self.assertRaises(ValueError):
            verify(self.suite, core_only=False, full=True)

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
        self.suite.set("tests", "6")
        with self.assertRaises(ValueError):
            verify(self.suite, core_only=False, full=True)
        ET.SubElement(self.suite, "testcase", name="model.startup", status="run")
        with self.assertRaises(ValueError):
            verify(self.suite, core_only=False, full=True)
