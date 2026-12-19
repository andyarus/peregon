import io
import json
from pathlib import Path
import socket
import struct
import subprocess
import sys
import unittest
from unittest import mock

from simulator.peregon_simulator import (
    FRAME_SIZE,
    SCENARIOS,
    Step,
    Telemetry,
    crc16_ccitt_false,
    pack_frame,
    main,
    run,
    scenario_steps,
    _select_interactively,
)


ROOT = Path(__file__).resolve().parents[1]
SIMULATOR = ROOT / "simulator" / "peregon_simulator.py"


def fields(payload):
    return struct.unpack("!2sBBIHHhHHHHH", payload)


def warning_transitions(values):
    speeding = False
    doors = False
    transitions = []
    for index, value in enumerate(values):
        if value is None:
            continue
        next_doors = value.doors_open and value.speed_tenths > 0
        if next_doors != doors:
            transitions.append((index, "doors-on" if next_doors else "doors-off"))
            doors = next_doors
        next_speeding = (value.speed_tenths > value.speed_limit * 10 if not speeding
                         else value.speed_tenths > value.speed_limit * 10 - 10)
        if next_speeding != speeding:
            transitions.append((index, "speed-on" if next_speeding else "speed-off"))
            speeding = next_speeding
    return transitions


class SimulatorTest(unittest.TestCase):
    def test_interactive_selection_rejects_out_of_range_numbers(self):
        class TerminalInput:
            def __init__(self, value):
                self.value = value

            def isatty(self):
                return True

            def readline(self):
                return self.value

        for value in ("0\n", "-1\n", "7\n", "x\n"):
            stdout = io.StringIO()
            stderr = io.StringIO()
            with self.subTest(value=value), mock.patch("sys.stdin", TerminalInput(value)), \
                    mock.patch("sys.stdout", stdout), mock.patch("sys.stderr", stderr), \
                    self.assertRaises(ValueError):
                _select_interactively()
            self.assertEqual(stdout.getvalue(), "")
            self.assertIn("Номер сценария:", stderr.getvalue())
        expected_menu = (
            "Выберите сценарий:\n"
            "  1. Обычная поездка (trip)\n"
            "  2. Превышение (overspeed)\n"
            "  3. Двери в движении (doors)\n"
            "  4. Обрыв (disconnect)\n"
            "  5. Ошибки пакетов (errors)\n"
            "  6. Показ (demo)\n"
            "Номер сценария: "
        )
        for number, expected in enumerate(SCENARIOS, start=1):
            value = f"{number}\n"
            stdout = io.StringIO()
            stderr = io.StringIO()
            with self.subTest(value=value), mock.patch("sys.stdin", TerminalInput(value)), \
                    mock.patch("sys.stdout", stdout), mock.patch("sys.stderr", stderr):
                self.assertEqual(_select_interactively(), expected)
            self.assertEqual(stdout.getvalue(), "")
            self.assertEqual(stderr.getvalue(), expected_menu)

            with mock.patch("sys.stdin", TerminalInput(value)), \
                    mock.patch("sys.stdout", io.StringIO()), \
                    mock.patch("sys.stderr", io.StringIO()), \
                    mock.patch("simulator.peregon_simulator.run", return_value=0) as run_mock:
                self.assertEqual(main(["--steps", "1", "--quiet"]), 0)
            self.assertEqual(run_mock.call_args.args[0], scenario_steps(expected)[:1])

    def test_reference_frames_and_ranges(self):
        telemetry = Telemetry(0, 60, -25, 480, 3100, 850, False)
        first = pack_frame(42, 1, telemetry)
        self.assertEqual(
            first.hex(" ").upper(),
            "50 47 01 00 00 00 00 2A 00 00 00 3C FF E7 01 E0 "
            "0C 1C 03 52 00 01 D0 22",
        )
        second = pack_frame(42, 1, Telemetry(467, 60, -25, 480, 3100, 850))
        self.assertEqual(second[8:10], bytes.fromhex("01 D3"))
        self.assertEqual(second[-2:], bytes.fromhex("9D 22"))
        self.assertEqual(crc16_ccitt_false(second[:-2]), 0x9D22)

        bounds = {
            "speed_tenths": (0, 1600),
            "speed_limit": (1, 160),
            "effort_percent": (-100, 100),
            "pressure_kpa": (0, 1000),
            "voltage_v": (0, 5000),
            "distance_m": (0, 65535),
        }
        for name, (low, high) in bounds.items():
            for value in (low, high):
                values = telemetry.__dict__ | {name: value}
                with self.subTest(field=name, value=value):
                    self.assertEqual(len(pack_frame(0, 1, Telemetry(**values))), FRAME_SIZE)
            for value in (low - 1, high + 1, True):
                values = telemetry.__dict__ | {name: value}
                with self.subTest(field=name, value=value), self.assertRaises(ValueError):
                    pack_frame(0, 1, Telemetry(**values))
        for frame_number in (0, 0xFFFFFFFF):
            self.assertEqual(len(pack_frame(frame_number, 1, telemetry)), FRAME_SIZE)
        for session in (1, 0xFFFF):
            self.assertEqual(len(pack_frame(0, session, telemetry)), FRAME_SIZE)
        for frame_number, session in (
            (-1, 1), (0x1_0000_0000, 1), (True, 1), (0, 0), (0, 65536), (0, True),
        ):
            with self.subTest(frame_number=frame_number, session=session), \
                    self.assertRaises(ValueError):
                pack_frame(frame_number, session, telemetry)
        with self.assertRaises(ValueError):
            pack_frame(0, 1, Telemetry(0, 60, 0, 0, 0, 0, 0))

    def test_scenario_contracts_and_repeatability(self):
        self.assertEqual(tuple(SCENARIOS),
                         ("trip", "overspeed", "doors", "disconnect", "errors", "demo"))
        for name in SCENARIOS:
            with self.subTest(name=name):
                first = scenario_steps(name)
                second = scenario_steps(name)
                self.assertEqual(first, second)
                self.assertEqual([step.index for step in first], list(range(len(first))))
                for step in first:
                    if step.emission is not None:
                        self.assertEqual(len(pack_frame(step.emission.frame_number, 1,
                                                        step.emission.telemetry)), FRAME_SIZE)

        trip = [step.emission.telemetry for step in scenario_steps("trip")]
        self.assertEqual((trip[0].speed_tenths, trip[-1].speed_tenths), (0, 0))
        self.assertTrue(any(value.speed_tenths > 0 for value in trip))
        self.assertTrue(all(not value.doors_open for value in trip if value.speed_tenths > 0))
        self.assertTrue(all(value.speed_tenths <= value.speed_limit * 10 for value in trip))
        self.assertEqual(warning_transitions(trip), [])

        overspeed = [step.emission.telemetry for step in scenario_steps("overspeed")]
        self.assertTrue(any(value.speed_tenths > value.speed_limit * 10 for value in overspeed))
        self.assertTrue(any(value.speed_tenths <= value.speed_limit * 10 - 10
                            for value in overspeed[30:]))
        self.assertEqual(warning_transitions(overspeed), [(10, "speed-on"), (30, "speed-off")])

        doors = [step.emission.telemetry for step in scenario_steps("doors")]
        self.assertFalse(doors[9].doors_open)
        self.assertTrue(doors[10].doors_open)
        self.assertFalse(doors[30].doors_open)
        self.assertTrue(all(value.speed_tenths > 0 for value in doors))
        self.assertEqual(warning_transitions(doors), [(10, "doors-on"), (30, "doors-off")])

        disconnect = scenario_steps("disconnect")
        self.assertTrue(all(step.emission is None for step in disconnect[10:40]))
        self.assertEqual(len([step for step in disconnect if step.emission is None]), 30)
        self.assertEqual(
            [step.emission.frame_number for step in disconnect if step.emission is not None],
            list(range(20)),
        )
        self.assertEqual(warning_transitions(
            [step.emission.telemetry if step.emission is not None else None
             for step in disconnect]), [])

        errors = [step.emission for step in scenario_steps("errors")]
        self.assertEqual([value.frame_number for value in errors], [0, 1, 2, 1, 0, 2])
        self.assertEqual([value.purpose for value in errors],
                         ["regular", "regular", "bad-crc", "duplicate", "old", "recovery"])
        self.assertTrue(errors[2].corrupt_crc)

        demo = scenario_steps("demo")
        emitted = [step for step in demo if step.emission is not None]
        self.assertEqual((len(demo), len(emitted)), (600, 540))
        self.assertTrue(all(step.emission is None for step in demo[:20]))
        self.assertTrue(all(step.emission is None for step in demo[320:360]))
        self.assertEqual(demo[319].emission.frame_number, 299)
        self.assertEqual(demo[360].emission.frame_number, 300)
        self.assertEqual([step.emission.frame_number for step in emitted], list(range(540)))
        self.assertTrue(all(not step.emission.telemetry.doors_open for step in demo[:550]
                            if step.emission is not None))
        self.assertTrue(all(step.emission.telemetry.speed_tenths == 0
                            and step.emission.telemetry.doors_open
                            for step in demo[550:]))
        reference = {
            20: (0, 80, 0, 3000, False),
            49: (0, 80, 0, 3000, False),
            50: (0, 80, 0, 3000, False),
            199: (720, 80, 60, 1808, False),
            200: (720, 60, -20, 1800, False),
            299: (580, 60, -20, 1305, False),
            300: (580, 60, 0, 1300, False),
            319: (580, 60, 0, 1300, False),
            360: (580, 60, 0, 1300, False),
            399: (580, 60, 0, 1300, False),
            400: (580, 60, -60, 1300, False),
            549: (0, 60, -60, 0, False),
            550: (0, 60, 0, 0, True),
            599: (0, 60, 0, 0, True),
        }
        for index, expected in reference.items():
            value = demo[index].emission.telemetry
            with self.subTest(demo_step=index):
                self.assertEqual((value.speed_tenths, value.speed_limit,
                                  value.effort_percent, value.distance_m,
                                  value.doors_open), expected)
        acceleration_effort = [demo[index].emission.telemetry.effort_percent
                               for index in range(50, 200)]
        self.assertTrue(all(left <= right for left, right in
                            zip(acceleration_effort, acceleration_effort[1:])))
        self.assertGreater(len(set(acceleration_effort)), 2)
        self.assertGreater(acceleration_effort[-1], acceleration_effort[0])
        demo_values = [step.emission.telemetry if step.emission is not None else None
                       for step in demo]
        self.assertEqual(warning_transitions(demo_values),
                         [(200, "speed-on"), (292, "speed-off")])

    def test_different_session_changes_only_session_and_crc(self):
        for name in SCENARIOS:
            for step in scenario_steps(name):
                if step.emission is None:
                    continue
                one = pack_frame(step.emission.frame_number, 1, step.emission.telemetry)
                two = pack_frame(step.emission.frame_number, 2, step.emission.telemetry)
                with self.subTest(name=name, step=step.index):
                    self.assertEqual(one[:20], two[:20])
                    self.assertEqual(one[20:22], b"\x00\x01")
                    self.assertEqual(two[20:22], b"\x00\x02")
                    self.assertEqual(crc16_ccitt_false(one[:-2]), int.from_bytes(one[-2:], "big"))
                    self.assertEqual(crc16_ccitt_false(two[:-2]), int.from_bytes(two[-2:], "big"))

    def test_separate_process_sends_at_10_hz(self):
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as receiver:
            receiver.bind(("127.0.0.1", 0))
            receiver.settimeout(2)
            port = receiver.getsockname()[1]
            result = subprocess.run(
                [sys.executable, str(SIMULATOR), "--scenario", "trip", "--session", "7",
                 "--port", str(port), "--steps", "3"],
                cwd=ROOT, capture_output=True, text=True, timeout=3, check=False,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            packets = [receiver.recv(FRAME_SIZE + 1) for _ in range(3)]

        records = [json.loads(line) for line in result.stdout.splitlines()]
        self.assertEqual(len(records), 3)
        self.assertEqual([record["kind"] for record in records], ["sent"] * 3)
        starts = [record["started_ns"] for record in records]
        for delta in (starts[1] - starts[0], starts[2] - starts[1]):
            self.assertGreaterEqual(delta, 40_000_000)
            self.assertLess(delta, 300_000_000)
        self.assertEqual([fields(packet)[3] for packet in packets], [0, 1, 2])
        self.assertTrue(all(fields(packet)[10] == 7 for packet in packets))
        self.assertEqual([packet.hex() for packet in packets],
                         [record["payload_hex"] for record in records])

    def test_error_scenario_uses_actual_corrupt_duplicate_and_old_packets(self):
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as receiver:
            receiver.bind(("127.0.0.1", 0))
            receiver.settimeout(2)
            port = receiver.getsockname()[1]
            result = subprocess.run(
                [sys.executable, str(SIMULATOR), "--scenario", "errors", "--session", "9",
                 "--port", str(port), "--quiet"],
                cwd=ROOT, capture_output=True, text=True, timeout=3, check=False,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            packets = [receiver.recv(FRAME_SIZE + 1) for _ in range(6)]

        self.assertEqual([fields(packet)[3] for packet in packets], [0, 1, 2, 1, 0, 2])
        self.assertNotEqual(crc16_ccitt_false(packets[2][:-2]),
                            int.from_bytes(packets[2][-2:], "big"))
        self.assertEqual(packets[1], packets[3])
        self.assertEqual(packets[0], packets[4])
        self.assertEqual(crc16_ccitt_false(packets[5][:-2]),
                         int.from_bytes(packets[5][-2:], "big"))

    def test_right_boundary_is_missed_and_late_steps_are_not_batched(self):
        class FakeSocket:
            def __init__(self):
                self.packets = []

            def __enter__(self):
                return self

            def __exit__(self, *_):
                return False

            def sendto(self, payload, address):
                self.packets.append((payload, address))
                return len(payload)

        one = scenario_steps("trip")[:1]
        sender = FakeSocket()
        records = []
        with mock.patch("simulator.peregon_simulator.socket.socket", return_value=sender), \
                mock.patch("simulator.peregon_simulator.time.monotonic_ns",
                           side_effect=[0, 0, 100_000_000, 100_000_000]), \
                mock.patch("simulator.peregon_simulator.time.sleep"):
            self.assertEqual(run(one, session=1, host="127.0.0.1", port=45454,
                                 log=records.append), 0)
        self.assertEqual([record["kind"] for record in records], ["missed"])
        self.assertTrue({"session", "frame_number", "payload_hex", "speed_tenths",
                         "doors_open"}.isdisjoint(records[0]))
        self.assertEqual(sender.packets, [])

        three = scenario_steps("trip")[:3]
        sender = FakeSocket()
        records = []
        clock = [0, 0, 0, 0, 250_000_000, 250_000_000,
                 250_000_000, 250_000_000, 250_000_000, 250_000_000]
        with mock.patch("simulator.peregon_simulator.socket.socket", return_value=sender), \
                mock.patch("simulator.peregon_simulator.time.monotonic_ns", side_effect=clock), \
                mock.patch("simulator.peregon_simulator.time.sleep"):
            self.assertEqual(run(three, session=1, host="127.0.0.1", port=45454,
                                 log=records.append), 2)
        self.assertEqual([record["kind"] for record in records],
                         ["sent", "missed", "sent"])
        self.assertEqual([fields(packet)[3] for packet, _ in sender.packets], [0, 1])

        class MutableClock:
            now = 0

            def monotonic_ns(self):
                return self.now

        clock = MutableClock()
        sender = FakeSocket()
        records = []
        original_payload = __import__(
            "simulator.peregon_simulator", fromlist=["_payload"]).__dict__["_payload"]
        calls = 0

        def delayed_payload(emission, session):
            nonlocal calls
            payload = original_payload(emission, session)
            if calls == 0:
                clock.now = 120_000_000
            calls += 1
            return payload

        with mock.patch("simulator.peregon_simulator.socket.socket", return_value=sender), \
                mock.patch("simulator.peregon_simulator.time.monotonic_ns",
                           side_effect=clock.monotonic_ns), \
                mock.patch("simulator.peregon_simulator.time.sleep"), \
                mock.patch("simulator.peregon_simulator._payload",
                           side_effect=delayed_payload):
            self.assertEqual(run(three[:2], session=1, host="127.0.0.1", port=45454,
                                 log=records.append), 1)
        self.assertEqual([record["kind"] for record in records], ["missed", "sent"])
        self.assertEqual([fields(packet)[3] for packet, _ in sender.packets], [0])

        class EntryClock:
            def __init__(self):
                self.now = 0
                self.calls = 0

            def monotonic_ns(self):
                self.calls += 1
                if self.calls == 2:
                    self.now = 90_000_000
                return self.now

        class TimedSocket(FakeSocket):
            def __init__(self, clock, size=FRAME_SIZE):
                super().__init__()
                self.clock = clock
                self.size = size
                self.entries = []

            def sendto(self, payload, address):
                self.entries.append(self.clock.now)
                self.clock.now = 110_000_000
                self.packets.append((payload, address))
                return self.size

        clock = EntryClock()
        sender = TimedSocket(clock)
        records = []
        with mock.patch("simulator.peregon_simulator.socket.socket", return_value=sender), \
                mock.patch("simulator.peregon_simulator.time.monotonic_ns",
                           side_effect=clock.monotonic_ns), \
                mock.patch("simulator.peregon_simulator.time.sleep"):
            self.assertEqual(run(one, session=1, host="127.0.0.1", port=45454,
                                 log=records.append), 1)
        self.assertEqual(sender.entries, [90_000_000])
        self.assertEqual(records[0]["started_ns"], sender.entries[0])
        self.assertEqual(records[0]["finished_ns"], 110_000_000)

        clock = EntryClock()
        sender = TimedSocket(clock, size=FRAME_SIZE - 1)
        records = []
        with mock.patch("simulator.peregon_simulator.socket.socket", return_value=sender), \
                mock.patch("simulator.peregon_simulator.time.monotonic_ns",
                           side_effect=clock.monotonic_ns), \
                mock.patch("simulator.peregon_simulator.time.sleep"), \
                self.assertRaises(OSError):
            run(one, session=1, host="127.0.0.1", port=45454, log=records.append)
        self.assertEqual(records, [])

        sender = FakeSocket()
        records = []
        with mock.patch("simulator.peregon_simulator.socket.socket", return_value=sender), \
                mock.patch("simulator.peregon_simulator.time.monotonic_ns",
                           side_effect=[0, 0, 100_000_000, 100_000_000]), \
                mock.patch("simulator.peregon_simulator.time.sleep"):
            self.assertEqual(run([Step(0, None)], session=1, host="127.0.0.1", port=45454,
                                 log=records.append), 0)
        self.assertEqual(set(records[0]), {"kind", "step", "scheduled_ns", "started_ns"})
        self.assertEqual(records[0]["kind"], "missed")


if __name__ == "__main__":
    unittest.main()
