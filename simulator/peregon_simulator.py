#!/usr/bin/env python3
"""Send deterministic Peregon telemetry scenarios over local UDP."""

from __future__ import annotations

import argparse
from dataclasses import asdict, dataclass, replace
import json
import socket
import struct
import sys
import time
from typing import Callable, Iterable, Sequence


TICK_SECONDS = 0.1
FRAME_SIZE = 24
DEFAULT_HOST = "127.0.0.1"
DEFAULT_PORT = 45454
SCENARIOS = ("trip", "overspeed", "doors", "disconnect", "errors", "demo")
SCENARIO_TITLES = {
    "trip": "Обычная поездка",
    "overspeed": "Превышение",
    "doors": "Двери в движении",
    "disconnect": "Обрыв",
    "errors": "Ошибки пакетов",
    "demo": "Показ",
}


@dataclass(frozen=True)
class Telemetry:
    speed_tenths: int
    speed_limit: int
    effort_percent: int
    pressure_kpa: int
    voltage_v: int
    distance_m: int
    doors_open: bool = False


@dataclass(frozen=True)
class Emission:
    frame_number: int
    telemetry: Telemetry
    corrupt_crc: bool = False
    purpose: str = "regular"


@dataclass(frozen=True)
class Step:
    index: int
    emission: Emission | None


def crc16_ccitt_false(data: bytes) -> int:
    crc = 0xFFFF
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ (0x1021 if crc & 0x8000 else 0)) & 0xFFFF
    return crc


def _bounded(name: str, value: int, low: int, high: int) -> None:
    if isinstance(value, bool) or not isinstance(value, int) or not low <= value <= high:
        raise ValueError(f"{name} must be an integer from {low} to {high}")


def pack_frame(frame_number: int, session: int, telemetry: Telemetry) -> bytes:
    _bounded("frame number", frame_number, 0, 0xFFFFFFFF)
    _bounded("session", session, 1, 0xFFFF)
    _bounded("speed", telemetry.speed_tenths, 0, 1600)
    _bounded("speed limit", telemetry.speed_limit, 1, 160)
    _bounded("effort", telemetry.effort_percent, -100, 100)
    _bounded("pressure", telemetry.pressure_kpa, 0, 1000)
    _bounded("voltage", telemetry.voltage_v, 0, 5000)
    _bounded("distance", telemetry.distance_m, 0, 0xFFFF)
    if not isinstance(telemetry.doors_open, bool):
        raise ValueError("doors_open must be a boolean")

    prefix = struct.pack(
        "!2sBBIHHhHHHH",
        b"PG",
        1,
        int(telemetry.doors_open),
        frame_number,
        telemetry.speed_tenths,
        telemetry.speed_limit,
        telemetry.effort_percent,
        telemetry.pressure_kpa,
        telemetry.voltage_v,
        telemetry.distance_m,
        session,
    )
    return prefix + struct.pack("!H", crc16_ccitt_false(prefix))


def _values(
    speed: int,
    *,
    limit: int = 80,
    effort: int = 0,
    pressure: int = 480,
    voltage: int = 3100,
    distance: int = 2000,
    doors: bool = False,
) -> Telemetry:
    return Telemetry(speed, limit, effort, pressure, voltage, distance, doors)


def _regular_steps(values: Iterable[Telemetry | None]) -> list[Step]:
    frame_number = 0
    result = []
    for index, telemetry in enumerate(values):
        emission = None
        if telemetry is not None:
            emission = Emission(frame_number, telemetry)
            frame_number = (frame_number + 1) & 0xFFFFFFFF
        result.append(Step(index, emission))
    return result


def _trip() -> list[Step]:
    values = []
    for index in range(60):
        if index < 10:
            speed = 0
        elif index < 35:
            speed = (index - 9) * 24
        else:
            speed = max(0, (59 - index) * 24)
        effort = 0 if speed == 0 else (45 if index < 35 else -45)
        values.append(_values(speed, effort=effort, distance=max(0, 2000 - index * 12)))
    return _regular_steps(values)


def _overspeed() -> list[Step]:
    values = []
    for index in range(50):
        speed = 500 if index < 10 else 610 if index < 30 else 590
        values.append(_values(speed, limit=60, effort=20, distance=1500 - index * 5))
    return _regular_steps(values)


def _doors() -> list[Step]:
    values = []
    for index in range(50):
        values.append(_values(400, doors=10 <= index < 30, effort=20,
                              distance=1200 - index * 4))
    return _regular_steps(values)


def _disconnect() -> list[Step]:
    values = [
        None if 10 <= index < 40 else _values(420, effort=20, distance=1000 - index * 3)
        for index in range(50)
    ]
    return _regular_steps(values)


def _errors() -> list[Step]:
    first = _values(420, limit=60, effort=10, distance=900)
    second = replace(first, speed_tenths=430, distance_m=890)
    third = replace(first, speed_tenths=440, distance_m=880)
    emissions = [
        Emission(0, first),
        Emission(1, second),
        Emission(2, third, corrupt_crc=True, purpose="bad-crc"),
        Emission(1, second, purpose="duplicate"),
        Emission(0, first, purpose="old"),
        Emission(2, third, purpose="recovery"),
    ]
    return [Step(index, emission) for index, emission in enumerate(emissions)]


def _demo_values(index: int) -> Telemetry | None:
    if index < 20 or 320 <= index < 360:
        return None
    if index < 50:
        return _values(0, distance=3000)
    if index < 200:
        part = index - 50
        speed = min(720, round(720 * part / 149))
        effort = round(60 * part / 149)
        return _values(speed, effort=effort, distance=3000 - part * 8)
    if index < 300:
        part = index - 200
        speed = 720 - round(140 * part / 99)
        return _values(speed, limit=60, effort=-20, distance=1800 - part * 5)
    if index < 400:
        return _values(580, limit=60, effort=0, distance=1300)
    if index < 550:
        part = index - 400
        speed = 580 - round(580 * part / 149)
        return _values(speed, limit=60, effort=-60, distance=max(0, 1300 - part * 9))
    return _values(0, limit=60, distance=0, doors=True)


def _demo() -> list[Step]:
    return _regular_steps(_demo_values(index) for index in range(600))


def scenario_steps(name: str) -> list[Step]:
    builders = {
        "trip": _trip,
        "overspeed": _overspeed,
        "doors": _doors,
        "disconnect": _disconnect,
        "errors": _errors,
        "demo": _demo,
    }
    try:
        return builders[name]()
    except KeyError as error:
        raise ValueError(f"unknown scenario: {name}") from error


def _payload(emission: Emission, session: int) -> bytes:
    payload = pack_frame(emission.frame_number, session, emission.telemetry)
    if emission.corrupt_crc:
        payload = payload[:-1] + bytes([payload[-1] ^ 0x01])
    return payload


def run(
    steps: Sequence[Step],
    *,
    session: int,
    host: str,
    port: int,
    log: Callable[[dict[str, object]], None],
) -> int:
    _bounded("session", session, 1, 0xFFFF)
    _bounded("port", port, 1, 0xFFFF)
    if host != DEFAULT_HOST:
        raise ValueError(f"host must be {DEFAULT_HOST}")

    started_ns = time.monotonic_ns()
    interval_ns = int(TICK_SECONDS * 1_000_000_000)
    sent = 0
    automatic_numbering = all(
        step.emission is None or step.emission.purpose == "regular" for step in steps)
    next_frame_number = 0
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender:
        for step in steps:
            deadline_ns = started_ns + step.index * interval_ns
            remaining_ns = deadline_ns - time.monotonic_ns()
            if remaining_ns > 0:
                time.sleep(remaining_ns / 1_000_000_000)
            if step.emission is None:
                send_started_ns = time.monotonic_ns()
                if send_started_ns >= deadline_ns + interval_ns:
                    log({"kind": "missed", "step": step.index,
                         "scheduled_ns": deadline_ns, "started_ns": send_started_ns})
                    continue
                log({"kind": "silence", "step": step.index,
                     "scheduled_ns": deadline_ns, "started_ns": send_started_ns})
                continue

            emission = step.emission
            if automatic_numbering:
                emission = replace(emission, frame_number=next_frame_number)
            payload = _payload(emission, session)
            send_started_ns = time.monotonic_ns()
            if send_started_ns >= deadline_ns + interval_ns:
                log({"kind": "missed", "step": step.index,
                     "scheduled_ns": deadline_ns, "started_ns": send_started_ns})
                continue
            size = sender.sendto(payload, (host, port))
            finished_ns = time.monotonic_ns()
            if size != FRAME_SIZE:
                raise OSError(f"short UDP send: {size} of {FRAME_SIZE} bytes")
            sent += 1
            if automatic_numbering:
                next_frame_number = (next_frame_number + 1) & 0xFFFFFFFF
            record = {
                "kind": "sent",
                "step": step.index,
                "scheduled_ns": deadline_ns,
                "started_ns": send_started_ns,
                "finished_ns": finished_ns,
                "bytes_sent": size,
                "session": session,
                "frame_number": emission.frame_number,
                "purpose": emission.purpose,
                "crc_valid": not emission.corrupt_crc,
                "payload_hex": payload.hex(),
            }
            record.update(asdict(emission.telemetry))
            log(record)
    if steps:
        end_ns = started_ns + (steps[-1].index + 1) * interval_ns
        remaining_ns = end_ns - time.monotonic_ns()
        if remaining_ns > 0:
            time.sleep(remaining_ns / 1_000_000_000)
    return sent


def _select_interactively() -> str:
    if not sys.stdin.isatty():
        raise ValueError("--scenario is required when standard input is not interactive")
    print("Выберите сценарий:", file=sys.stderr)
    for index, name in enumerate(SCENARIOS, start=1):
        print(f"  {index}. {SCENARIO_TITLES[name]} ({name})", file=sys.stderr)
    print("Номер сценария: ", end="", file=sys.stderr, flush=True)
    choice = sys.stdin.readline().strip()
    try:
        number = int(choice)
        if not 1 <= number <= len(SCENARIOS):
            raise ValueError
        return SCENARIOS[number - 1]
    except ValueError as error:
        raise ValueError("scenario number must be from 1 to 6") from error


def parse_args(argv: Sequence[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scenario", choices=SCENARIOS)
    parser.add_argument("--session", type=int, default=1)
    parser.add_argument("--host", default=DEFAULT_HOST)
    parser.add_argument("--port", type=int, default=DEFAULT_PORT)
    parser.add_argument("--steps", type=int,
                        help="send only the first N 100 ms scenario intervals")
    parser.add_argument("--quiet", action="store_true", help="do not write JSONL observations")
    return parser.parse_args(argv)


def main(argv: Sequence[str] | None = None) -> int:
    args = parse_args(argv)
    try:
        scenario = args.scenario or _select_interactively()
        steps = scenario_steps(scenario)
        if args.steps is not None:
            if not 1 <= args.steps <= len(steps):
                raise ValueError(f"steps must be from 1 to {len(steps)}")
            steps = steps[:args.steps]
        logger = (lambda record: None) if args.quiet else (
            lambda record: print(json.dumps(record, ensure_ascii=False), flush=True)
        )
        run(steps, session=args.session, host=args.host, port=args.port, log=logger)
    except (OSError, ValueError) as error:
        print(f"peregon-simulator: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
