"""T-27. Measure a local panel at 10 Hz. Runs below 1800 s are smoke tests."""

import argparse
from contextlib import closing
import csv
from dataclasses import astuple, dataclass
import hashlib
import json
import os
from pathlib import Path
import platform
import random
import socket
import sqlite3
import sys
from tempfile import TemporaryDirectory
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "tools"), str(ROOT / "simulator")]
from demo_checks import REJECTIONS, TICK_NS, compare, require
from peregon_simulator import Telemetry, pack_frame
from record_demo import free_port, status

MAX_SLIP_NS = 500_000_000
TIMEOUT_NS = 500_000_000


@dataclass(frozen=True)
class Sample:
    frame: int
    sent_ns: int
    done_ns: int
    observed_ns: int
    rss_bytes: int
    cpu_s: float


def verify_status(data, session, number):
    expected = dict(session=session, frame=number or None, accepted_frames=number,
                    connection="live" if number else "waiting",
                    rejected=dict.fromkeys(REJECTIONS.split(), 0),
                    source_errors=0, discarded_after_error=0, discarded_after_pause=0,
                    input_fault=False, sqlite="ready", unsaved_events=0)
    compare({key: data[key] for key in expected}, expected,
            f"Expected session {session}, {number} accepted, no errors. Received {data}")


def observe(port, session, number, deadline):
    while time.monotonic_ns() < deadline:
        data = status(port)
        now = time.monotonic_ns()
        if now > deadline:
            break
        # The first HTTP reply can still describe the previous publication.
        if data["frame"] == number:
            verify_status(data, session, number)
            return data, now
        verify_status(data, session, number - 1)
        time.sleep(0.002)
    raise ValueError(f"HTTP observation timeout for frame {number}")


def verify_events(rows, session):
    compare(rows, [("1", session, 1, 0)], f"Expected only the initial connection, got {rows}")


def summarize(rows, seconds, end):
    require(len(rows) == seconds * 10 and rows, "Incomplete sample set")
    start = rows[0].sent_ns
    duration = (end - start) / 1e9
    require(duration >= seconds, "Short measurement window")
    latency, slip, intervals = [], [], []
    for i, row in enumerate(rows):
        delay = row.sent_ns - (start + i * TICK_NS)
        require(row.frame == i + 1 and 0 <= delay <= MAX_SLIP_NS, f"Off schedule at {i + 1}")
        require(row.sent_ns <= row.done_ns <= row.observed_ns <= min(end, row.sent_ns + TIMEOUT_NS),
                f"Invalid timestamps at {i + 1}")
        if i:
            require(rows[i - 1].observed_ns < row.sent_ns, f"Missing observation before {i + 1}")
            intervals.append((row.sent_ns - rows[i - 1].sent_ns) / 1e6)
        slip.append(delay / 1e6)
        latency.append((row.observed_ns - row.sent_ns) / 1e6)
    latency.sort()
    percentile = {f"p{p}": latency[(len(rows) * p - 1) // 100] for p in (50, 95, 99)}
    return dict(samples=len(rows), duration_s=duration, rate_hz=len(rows) / duration,
                latency_ms=percentile, max_schedule_slip_ms=max(slip),
                interval_min_ms=min(intervals), interval_max_ms=max(intervals),
                rss_peak_bytes=max(row.rss_bytes for row in rows))


def cpu_seconds(process):
    usage = process.cpu_times()
    return usage.user + usage.system


def wait_until(target):
    while (remaining := target - time.monotonic_ns()) > 0:
        time.sleep(remaining / 1e9)


def measure(process, output, report):
    session, udp, http = report["session"], report["udp"], report["http"]
    rows = []
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender, \
            output.open("x", newline="", encoding="utf-8") as stream:
        csv_out = csv.writer(stream)
        csv_out.writerow([*Sample.__annotations__, "scheduled_ns", "status_json"])
        report["rss_start_bytes"] = process.memory_info().rss
        initial_cpu = cpu_seconds(process)
        start = time.monotonic_ns()
        for i in range(report["planned"]):
            due = start + i * TICK_NS
            frame = i + 1
            packet = pack_frame(frame, session, Telemetry(400 + i % 100, 60, 15, 480, 3100, i % 65536))
            wait_until(due)
            sent = time.monotonic_ns()
            size = sender.sendto(packet, ("127.0.0.1", udp))
            done = time.monotonic_ns()
            require(size == 24, f"Short send at {frame}")
            report.update(sent=frame, last_send_ns=sent)
            if i == 0:
                # Include the final 100 ms period in the monotonic measurement.
                start = due = sent
                report["start_ns"] = start
            require(sent - due <= MAX_SLIP_NS, f"Late send at {frame}")
            data, observed = observe(http, session, frame, sent + TIMEOUT_NS)
            row = Sample(frame, sent, done, observed, process.memory_info().rss,
                         cpu_seconds(process) - initial_cpu)
            rows.append(row)
            report["samples"] = len(rows)
            csv_out.writerow([*astuple(row), due, json.dumps(data, separators=(",", ":"))])
            if frame % 10 == 0:
                stream.flush()
        wait_until(start + report["seconds"] * 1_000_000_000)
        end = time.monotonic_ns()
        used = cpu_seconds(process) - initial_cpu
        report.update(summarize(rows, report["seconds"], end))
        report.update(end_ns=end, cpu_s=used, cpu_percent_one_core=used * 100 / report["duration_s"],
                      rss_end_bytes=process.memory_info().rss)


def run(binary, output, report):
    import psutil
    from accept_ports import panel, expect

    udp, http = free_port(socket.SOCK_DGRAM), free_port(socket.SOCK_STREAM)
    session = report["session"]
    report.update(udp=udp, http=http, psutil=psutil.__version__,
                  panel_sha256=hashlib.sha256(binary.read_bytes()).hexdigest())
    with TemporaryDirectory() as directory:
        db = Path(directory).resolve() / "events.sqlite"
        with panel(binary, db, udp, http, session=session, trace=output / "panel.log") as child:
            expect(child, udp, http)
            report["initial"] = status(http)
            verify_status(report["initial"], session, 0)
            measure(psutil.Process(child.pid), output / "samples.csv", report)
            report["final"] = status(http)
            verify_status(report["final"], session, report["planned"])
            with closing(sqlite3.connect(db.as_uri() + "?mode=ro", uri=True, timeout=1)) as connection:
                report["events"] = connection.execute(
                    "SELECT sequence, session, frame, kind FROM events ORDER BY id").fetchall()
            verify_events(report["events"], session)
            require(child.poll() is None, "Panel exited during measurement")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--panel", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path, help="New or empty report directory")
    parser.add_argument("--seconds", type=int, default=1800)
    parser.add_argument("--seed", type=int, default=38)
    args = parser.parse_args(argv)
    if not 1 <= args.seconds <= 0xffffffff // 10:
        parser.error("Expected a positive duration within a single frame counter cycle")
    args.output.mkdir(parents=True, exist_ok=True)
    if any(args.output.iterdir()):
        parser.error("Output directory must be empty")
    report = dict(mode="smoke" if args.seconds < 1800 else "soak", verdict="failed",
                  seconds=args.seconds, seed=args.seed, session=random.Random(args.seed).randint(1, 65535),
                  planned=args.seconds * 10, sent=0, samples=0, period_ms=100,
                  host="127.0.0.1", os=platform.system(), kernel=platform.release(),
                  machine=platform.machine(), python=platform.python_version(),
                  qt_platform=os.environ.get("QT_QPA_PLATFORM", "default"),
                  expected="Frames 1..planned, live, zero errors, one initial SQLite connection event",
                  measurement="Monotonic sendto start to decoded GET /api/v1/status, nearest rank",
                  limits="Panel CPU user+system and RSS sampled per match. No display timing or queue load.")
    try:
        run(args.panel.resolve(strict=True), args.output, report)
        report["verdict"] = "passed"
    except (Exception, KeyboardInterrupt) as error:
        report["error"] = f"{type(error).__name__}: {error}"
        print(report["error"], file=sys.stderr)
    with (args.output / "report.json").open("x", encoding="utf-8") as stream:
        json.dump(report, stream, indent=2)
        stream.write("\n")
    print(report["mode"], report["verdict"], report["samples"], "/", report["planned"])
    return int(report["verdict"] != "passed")


if __name__ == "__main__":
    sys.exit(main())
