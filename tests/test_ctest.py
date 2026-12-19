import unittest
import xml.etree.ElementTree as ET

from tools.run_tests import verify


class CTestReportTest(unittest.TestCase):
    def setUp(self):
        self.suite = ET.Element("testsuite", tests="3")
        for name in ("decoder.frame_crc", "model.startup", "panel.startup"):
            ET.SubElement(self.suite, "testcase", name=name, status="run")

    def test_core_only(self):
        verify(self.suite, core_only=False)
        self.suite.remove(self.suite[-1])
        self.suite.set("tests", "2")
        verify(self.suite, core_only=True)
        with self.assertRaises(ValueError):
            verify(self.suite, core_only=False)

    def test_skipped_or_failed_among_passed(self):
        for status in ("disabled", "notrun", "fail"):
            with self.subTest(status=status), self.assertRaises(ValueError):
                self.suite[1].set("status", status)
                verify(self.suite, core_only=False)
        self.suite[1].set("status", "run")
        ET.SubElement(self.suite[1], "skipped")
        with self.assertRaises(ValueError):
            verify(self.suite, core_only=False)

    def test_partial_report_and_duplicate(self):
        self.suite.set("tests", "4")
        with self.assertRaises(ValueError):
            verify(self.suite, core_only=False)
        ET.SubElement(self.suite, "testcase", name="model.startup", status="run")
        with self.assertRaises(ValueError):
            verify(self.suite, core_only=False)
