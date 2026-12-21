"""Run CTest and reject missing, disabled or skipped checks in CI."""

import argparse
from pathlib import Path
import subprocess
import xml.etree.ElementTree as ET


def verify(suite, *, core_only, full):
    required = {"decoder.frame_crc", "model.startup", "model.events",
                "input.dispatcher", "input.fields", "simulator.protocol", "history.view"}
    required.update({"fault.validators", "soak.validators",
                     "quality.Trip.OnlyAcceptedPairsAdvanceTheBaseline",
                     "quality.Trip.WrapHasNoGapAndZeroIsAnInterval",
                     "quality.Trip.WideTotalsAndSaturation",
                     "quality.Trip.WindowEvictionPreservesRunExtrema",
                     "quality.Trip.RejectedPacketMayTriggerTimeoutButCannotRecover"})
    required.update(f"quality.Wire/Packet.RequiresWholeDatagram/{n}" for n in (0, 1, 22, 23, 24, 25))
    required.update(f"quality.Edge/Deadline.TimeoutPrecedesAdmission/{ms}" for ms in (1499, 1500, 1501))
    if full and not core_only:
        required.update({"fault.lab", "simulator.acceptance", "probe.outage", "panel.services", "panel.selection"})
    if not core_only:
        required.update({"panel.quality", "input.udp", "input.loop", "input.acceptance", "panel.startup", "panel.cards",
                         "history.store", "history.worker", "panel.history", "http.server",
                         "probe.calibration", "panel.layout", "panel.frames"})

    passed = set()
    for case in suite.findall("testcase"):
        name = case.get("name")
        if not name or name in passed:
            raise ValueError(f"Missing or duplicate test name: {name!r}")
        if case.get("status") != "run" or any(
            case.find(tag) is not None for tag in ("failure", "error", "skipped")
        ):
            raise ValueError(f"Test did not pass: {name}")
        passed.add(name)
    if missing := required - passed:
        raise ValueError(f"Missing tests: {sorted(missing)}")
    if len(passed) != int(suite.attrib["tests"]):
        raise ValueError("Incomplete CTest report")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build_dir")
    parser.add_argument("--config", choices=("Debug", "Release"), required=True)
    parser.add_argument("--fast", action="store_true")
    parser.add_argument("--core-only", action="store_true")
    args = parser.parse_args()
    report = Path(args.build_dir).resolve() / "Testing" / "ctest.xml"
    report.parent.mkdir(exist_ok=True)
    report.unlink(missing_ok=True)
    command = [
        "ctest", "--test-dir", args.build_dir, "-C", args.config,
        "--output-on-failure", "--no-tests=error", "--output-junit", str(report),
    ]
    if args.fast:
        command.extend(["-LE", "^(slow|integration)$"])
    subprocess.run(command, check=True)
    verify(ET.parse(report).getroot(), core_only=args.core_only, full=not args.fast)


if __name__ == "__main__":
    main()
