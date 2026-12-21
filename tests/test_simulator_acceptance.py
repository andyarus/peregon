"""Long sender-side T-10 acceptance with independent wire expectations."""

import binascii
from dataclasses import dataclass
import json
from pathlib import Path
import socket
import struct
import subprocess
import sys
import threading
import time
import unittest

from simulator.peregon_simulator import FRAME_SIZE, SCENARIOS


ROOT = Path(__file__).resolve().parents[1]
SIMULATOR = ROOT / "simulator" / "peregon_simulator.py"
INTERVAL_NS = 100_000_000
COMMON_KEYS = {"kind", "step", "scheduled_ns", "started_ns"}
TELEMETRY_KEYS = {
    "speed_tenths", "speed_limit", "effort_percent", "pressure_kpa",
    "voltage_v", "distance_m", "doors_open",
}
SENT_KEYS = COMMON_KEYS | TELEMETRY_KEYS | {
    "finished_ns", "bytes_sent", "session", "frame_number", "purpose",
    "crc_valid", "payload_hex",
}


@dataclass(frozen=True)
class Values:
    speed_tenths: int
    speed_limit: int = 80
    effort_percent: int = 0
    pressure_kpa: int = 480
    voltage_v: int = 3100
    distance_m: int = 2000
    doors_open: bool = False


@dataclass(frozen=True)
class ExpectedEmission:
    frame_number: int
    telemetry: Values
    corrupt_crc: bool = False
    purpose: str = "regular"


def regular_steps(values):
    frame_number = 0
    result = []
    for telemetry in values:
        if telemetry is None:
            result.append(None)
        else:
            result.append(ExpectedEmission(frame_number, telemetry))
            frame_number += 1
    return result


def expected_steps(name):
    if name == "trip":
        values = []
        for index in range(60):
            speed = (0 if index < 10 else (index - 9) * 24 if index < 35
                     else max(0, (59 - index) * 24))
            effort = 0 if speed == 0 else (45 if index < 35 else -45)
            values.append(Values(speed, effort_percent=effort,
                                 distance_m=max(0, 2000 - index * 12)))
        return regular_steps(values)
    if name == "overspeed":
        return regular_steps([
            Values(500 if index < 10 else 610 if index < 30 else 590,
                   speed_limit=60, effort_percent=20, distance_m=1500 - index * 5)
            for index in range(50)
        ])
    if name == "doors":
        return regular_steps([
            Values(400, effort_percent=20, distance_m=1200 - index * 4,
                   doors_open=10 <= index < 30)
            for index in range(50)
        ])
    if name == "disconnect":
        return regular_steps([
            None if 10 <= index < 40 else Values(
                420, effort_percent=20, distance_m=1000 - index * 3)
            for index in range(50)
        ])
    if name == "errors":
        first = Values(420, speed_limit=60, effort_percent=10, distance_m=900)
        second = Values(430, speed_limit=60, effort_percent=10, distance_m=890)
        third = Values(440, speed_limit=60, effort_percent=10, distance_m=880)
        return [
            ExpectedEmission(0, first),
            ExpectedEmission(1, second),
            ExpectedEmission(2, third, True, "bad-crc"),
            ExpectedEmission(1, second, purpose="duplicate"),
            ExpectedEmission(0, first, purpose="old"),
            ExpectedEmission(2, third, purpose="recovery"),
        ]
    if name == "demo":
        values = []
        for index in range(600):
            if index < 20 or 320 <= index < 360:
                values.append(None)
            elif index < 50:
                values.append(Values(0, distance_m=3000))
            elif index < 200:
                part = index - 50
                values.append(Values(round(720 * part / 149),
                                     effort_percent=round(60 * part / 149),
                                     distance_m=3000 - part * 8))
            elif index < 300:
                part = index - 200
                values.append(Values(720 - round(140 * part / 99), speed_limit=60,
                                     effort_percent=-20, distance_m=1800 - part * 5))
            elif index < 400:
                values.append(Values(580, speed_limit=60, distance_m=1300))
            elif index < 550:
                part = index - 400
                values.append(Values(580 - round(580 * part / 149), speed_limit=60,
                                     effort_percent=-60,
                                     distance_m=max(0, 1300 - part * 9)))
            else:
                values.append(Values(0, speed_limit=60, distance_m=0, doors_open=True))
        return regular_steps(values)
    raise AssertionError(f"missing independent scenario: {name}")


def expected_payload(emission, session):
    telemetry = emission.telemetry
    prefix = struct.pack(
        "!2sBBIHHhHHHH",
        b"PG", 1, int(telemetry.doors_open), emission.frame_number,
        telemetry.speed_tenths, telemetry.speed_limit, telemetry.effort_percent,
        telemetry.pressure_kpa, telemetry.voltage_v, telemetry.distance_m, session,
    )
    payload = prefix + struct.pack("!H", binascii.crc_hqx(prefix, 0xFFFF))
    if emission.corrupt_crc:
        payload = payload[:-1] + bytes([payload[-1] ^ 0x01])
    return payload


def decoded_payload(payload):
    (signature, version, flags, frame_number, speed, limit, effort, pressure,
     voltage, distance, session, checksum) = struct.unpack("!2sBBIHHhHHHHH", payload)
    return {
        "signature": signature, "version": version, "flags": flags,
        "frame_number": frame_number, "speed_tenths": speed, "speed_limit": limit,
        "effort_percent": effort, "pressure_kpa": pressure, "voltage_v": voltage,
        "distance_m": distance, "session": session,
        "crc_valid": binascii.crc_hqx(payload[:-2], 0xFFFF) == checksum,
    }


def run_scenario(name, session, receiver):
    plan = expected_steps(name)
    receiver.settimeout(0.2)
    port = receiver.getsockname()[1]
    expected_count = sum(emission is not None for emission in plan)
    received = []
    stop = threading.Event()

    def receive():
        while len(received) < expected_count and not stop.is_set():
            try:
                payload = receiver.recv(FRAME_SIZE + 1)
                received.append((time.monotonic_ns(), payload))
            except socket.timeout:
                pass

    receiver_thread = threading.Thread(target=receive, daemon=True)
    receiver_thread.start()
    process_started_ns = time.monotonic_ns()
    result = subprocess.run(
        [sys.executable, str(SIMULATOR), "--scenario", name,
         "--session", str(session), "--port", str(port)],
        cwd=ROOT, capture_output=True, text=True,
        timeout=len(plan) / 10 + 5, check=False,
    )
    process_finished_ns = time.monotonic_ns()
    receiver_thread.join(timeout=2)
    stop.set()
    receiver_thread.join(timeout=1)
    if result.returncode != 0:
        raise AssertionError(result.stderr)
    if receiver_thread.is_alive():
        raise AssertionError("UDP receiver did not stop")
    if len(received) != expected_count:
        raise AssertionError(f"received {len(received)} of {expected_count} datagrams")
    receiver.settimeout(0.05)
    with unittest.TestCase().assertRaises(socket.timeout):
        receiver.recv(FRAME_SIZE + 1)
    records = [json.loads(line) for line in result.stdout.splitlines()]
    return plan, records, received, process_finished_ns - process_started_ns


class SimulatorAcceptanceTest(unittest.TestCase):
    def test_each_scenario_twice_over_udp(self):
        for scenario_index, name in enumerate(SCENARIOS):
            normalized_runs = []
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as receiver:
                receiver.bind(("127.0.0.1", 0))
                port = receiver.getsockname()[1]
                for run_index in range(2):
                    session = 100 + scenario_index * 2 + run_index
                    with self.subTest(name=name, session=session, port=port):
                        plan, records, received, elapsed_ns = run_scenario(
                            name, session, receiver)
                        self.assertEqual(len(records), len(plan))
                        self.assertEqual([record["step"] for record in records],
                                         list(range(len(plan))))
                        first_scheduled_ns = records[0]["scheduled_ns"]
                        for index, (emission, record) in enumerate(zip(plan, records)):
                            self.assertEqual(record["kind"],
                                             "sent" if emission is not None else "silence")
                            self.assertEqual(set(record), SENT_KEYS if emission else COMMON_KEYS)
                            self.assertEqual(record["scheduled_ns"] - first_scheduled_ns,
                                             index * INTERVAL_NS)
                            self.assertLessEqual(record["scheduled_ns"], record["started_ns"])
                            self.assertLess(record["started_ns"],
                                            record["scheduled_ns"] + INTERVAL_NS)
                        self.assertGreaterEqual(elapsed_ns, len(plan) * INTERVAL_NS)
                        self.assertLess(elapsed_ns, len(plan) * INTERVAL_NS + 5_000_000_000)

                        sent_records = [record for record in records
                                        if record["kind"] == "sent"]
                        expected = [(index, emission) for index, emission in enumerate(plan)
                                    if emission is not None]
                        self.assertEqual(len(sent_records), len(expected))
                        self.assertEqual(len(received), len(expected))
                        received_by_step = {}
                        for record, (received_ns, packet), (step, emission) in zip(
                                sent_records, received, expected):
                            received_by_step[step] = received_ns
                            self.assertEqual(record["step"], step)
                            self.assertLessEqual(record["started_ns"], received_ns)
                            self.assertLess(received_ns, record["scheduled_ns"] + INTERVAL_NS)
                            self.assertLessEqual(record["started_ns"], record["finished_ns"])
                            self.assertEqual(record["bytes_sent"], FRAME_SIZE)
                            self.assertEqual(record["session"], session)
                            self.assertEqual(record["frame_number"], emission.frame_number)
                            self.assertEqual(record["purpose"], emission.purpose)
                            self.assertEqual(record["crc_valid"], not emission.corrupt_crc)
                            self.assertEqual(packet, expected_payload(emission, session))
                            self.assertEqual(record["payload_hex"], packet.hex())
                            decoded = decoded_payload(packet)
                            self.assertEqual(decoded["signature"], b"PG")
                            self.assertEqual(decoded["version"], 1)
                            self.assertEqual(decoded["flags"], int(emission.telemetry.doors_open))
                            self.assertEqual(decoded["frame_number"], emission.frame_number)
                            for key in TELEMETRY_KEYS - {"doors_open"}:
                                self.assertEqual(record[key], decoded[key])
                                self.assertEqual(record[key], getattr(emission.telemetry, key))
                            self.assertEqual(record["doors_open"], bool(decoded["flags"] & 1))
                            self.assertEqual(decoded["session"], session)
                            self.assertEqual(decoded["crc_valid"], not emission.corrupt_crc)

                        if name == "disconnect":
                            self.assertGreaterEqual(received_by_step[40] - received_by_step[9],
                                                    3_000_000_000)
                        if name == "demo":
                            self.assertGreaterEqual(received_by_step[360] - received_by_step[319],
                                                    4_000_000_000)
                        normalized_runs.append([
                            {key: value for key, value in record.items()
                             if key not in {"scheduled_ns", "started_ns", "finished_ns",
                                            "session", "payload_hex"}}
                            for record in records
                        ])
            # A failed subTest already reports its session. Never index an incomplete pair.
            self.assertEqual(len(normalized_runs), 2, f"{name}: expected two complete UDP runs")
            self.assertEqual(normalized_runs[0], normalized_runs[1])


if __name__ == "__main__":
    unittest.main()
