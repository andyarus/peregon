"""T-10. Run the production panel and simulator twice per scenario under Xvfb or explicitly offscreen."""

import argparse
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import re
import socket
import sqlite3
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT), str(ROOT / "tests"), str(ROOT / "tools")]
from demo_checks import REJECTIONS, compare, require
from record_demo import free_port, panel_window, process, status
from test_simulator_acceptance import INTERVAL_NS, SIMULATOR, expected_payload, expected_steps


# (frame, SQLite event kind) in addition to the initial connection.
EVENTS = {
    "trip": [],
    "overspeed": [(10, 5), (30, 6)],
    "doors": [(10, 3), (30, 4)],
    "disconnect": [(9, 1), (10, 2)],
    "errors": [],
    "demo": [(180, 5), (272, 6), (299, 1), (300, 2)],
}
REJECT = {"bad-crc": "crc", "duplicate": "duplicate", "old": "old_or_ambiguous"}


def check_sender(plan, steps, session):
    require(len(steps) == len(plan), f"Expected {len(plan)} simulator steps")
    origin = steps[0]["scheduled_ns"]
    sequence = []
    for i, (emission, record) in enumerate(zip(plan, steps)):
        where = f"Simulator step {i}"
        due, start = origin + i * INTERVAL_NS, record["started_ns"]
        require(type(start) is int and due <= start < due + INTERVAL_NS, where)
        expected = dict(step=i, scheduled_ns=due, started_ns=start, kind="silence")
        if emission is not None:
            finish = record["finished_ns"]
            require(type(finish) is int and start <= finish < due + INTERVAL_NS, where)
            packet = expected_payload(emission, session)
            expected.update(kind="sent", finished_ns=finish, bytes_sent=len(packet),
                            session=session, frame_number=emission.frame_number,
                            purpose=emission.purpose, crc_valid=not emission.corrupt_crc,
                            payload_hex=packet.hex(), **vars(emission.telemetry))
        compare(record, expected, where)
        # Bytes 20..23 are session and CRC, already checked for this run.
        sequence.append(record["payload_hex"][:40] if emission else None)
    return sequence


def expected_panel(name, plan, steps, session):
    """One required state per datagram (including rejections) and timeout."""
    state = dict(session=session, frame=None, connection="waiting", readings=None,
                 accepted_frames=0, alarms=dict(speed="inactive", doors="inactive"),
                 rejected=dict.fromkeys(REJECTIONS.split(), 0), discarded_after_pause=0,
                 source_errors=0, discarded_after_error=0, input_fault=False,
                 unsaved_events=0, sqlite="ready")
    yield state, None, None
    last = None
    for emission, record in zip(plan, steps):
        if emission is None:
            continue
        start = record["started_ns"]
        if emission.purpose in REJECT:
            key = REJECT[emission.purpose]
            rejected = state["rejected"].copy()
            rejected[key] += 1
            state = dict(state, rejected=rejected)
        else:
            frame, t, last = emission.frame_number, emission.telemetry, start
            readings = dict(speed_tenths_kmh=t.speed_tenths, speed_limit_kmh=t.speed_limit,
                            effort_percent=t.effort_percent, pressure_kpa=t.pressure_kpa,
                            voltage_v=t.voltage_v, distance_m=t.distance_m, doors_open=t.doors_open)
            speed = (name == "overspeed" and 10 <= frame < 30 or name == "demo" and 180 <= frame < 272)
            doors = name == "doors" and 10 <= frame < 30
            alarms = dict(speed="active" if speed else "inactive", doors="active" if doors else "inactive")
            state = dict(state, frame=frame, accepted_frames=frame + 1,
                         readings=readings, connection="live", alarms=alarms)
        yield state, start, last
        if (state["frame"], 1) in EVENTS[name]:
            yield dict(state, connection="lost", readings=None), last + 1_500_000_000, last


def screen_state(window):
    """Sample the 1920x1080 night theme on a 24-bit Xvfb display (BGRX)."""
    from Xlib import X

    def pixels(x, y, width, height):
        return window.get_image(x, y, width, height, X.ZPixmap, 0xffffffff).data

    speed = pixels(160, 137, 320, 90)
    return dict(speed=hashlib.sha256(speed).hexdigest(),
                doors_chip=pixels(920, 465, 1, 1)[:3].hex(),
                speed_chip=pixels(1830, 465, 1, 1)[:3].hex())


def appearance(name, body):
    # Trip needs one snapshot per phase, even as the speed changes every tick.
    moving = (name == "trip" and body["connection"] == "live"
              and body["readings"]["speed_tenths_kmh"] > 0)
    return body["connection"], body["alarms"], moving


def check_panel(name, plan, steps, session, samples, *, offscreen=False):
    states = list(expected_panel(name, plan, steps, session))
    origin = steps[0]["scheduled_ns"]
    require(samples and samples[0]["ns"] < origin, "No observation before simulator start")
    require(samples[-1]["ns"] >= origin + len(plan) * INTERVAL_NS, "Short observation")
    require(offscreen or "screen" in samples[0], "Missing initial screen")
    blank = None if offscreen else samples[0]["screen"]["speed"]
    zero = None
    shown = False
    revision = index = -1
    current = previous = None
    for sample in samples:
        body, ns = sample["status"], sample["ns"]
        where = f"REST at {(ns - origin) / 1e9:.3f} s, frame {body['frame']}"
        rev, age = body["revision"], body["age_ms"]
        require(type(rev) is int and rev >= revision, where)
        if rev == revision:
            compare(body, previous, f"Changed revision {rev}")
        revision = rev
        key = (body["accepted_frames"], body["rejected"], body["connection"])
        if index < 0 or key != current:
            index += 1
            require(index < len(states), where)
            state, start, last = states[index]
            if not offscreen and index and appearance(name, state) != appearance(name, states[index - 1][0]):
                require(shown, f"Missing screen before {where}")
                shown = False
            current = key
            require(start is None or ns >= start, f"Premature transition: {where}")
            if index + 1 < len(states):
                require(ns < states[index+1][1], f"Late transition: {where}")
        if last is None:
            require(age is None, where)
        else:
            elapsed = (ns - last) // 1_000_000
            require(type(age) is int and max(0, elapsed - 150) <= age <= elapsed
                    and (age >= 1500) == (state["connection"] == "lost"), where)
            if previous and body["frame"] == previous["frame"]:
                require(age >= previous["age_ms"], f"Age reset: {where}")
        compare(body, dict(state, revision=rev, age_ms=age), where)
        previous = body
        if "screen" in sample:
            screen = sample["screen"]
            require((screen["speed"] != blank) == (state["connection"] == "live"), where)
            if name == "trip" and state["connection"] == "live":
                require(isinstance(screen["speed"], str) and screen["speed"], where)
                if zero is None:
                    zero = screen["speed"]
                moving = state["readings"]["speed_tenths_kmh"] > 0
                require((screen["speed"] != zero) == moving, f"Trip speed pixels: {where}")
            for alarm, value in state["alarms"].items():
                compare(screen[alarm + "_chip"], "21394a" if value == "active" else "3a2a19", where)
            shown = True
    require((offscreen or shown) and index == len(states) - 1, f"Observed {index + 1}/{len(states)} states")
    if name == "demo":
        require(any(1_000_000_000 <= s["ns"] - origin < 2_000_000_000
                    and s["status"]["connection"] == "waiting" for s in samples), "Missing initial silence")


def check_events(name, plan, session, rows):
    expected = [(0, 0), *EVENTS[name]]
    require(len(rows) == len(expected), f"Expected {len(expected)} events, got {len(rows)}")
    run = rows[0][0]
    require(re.fullmatch("[A-F0-9]{32}", run), "Malformed run id")
    accepted = {e.frame_number: e.telemetry for e in plan if e and e.purpose not in REJECT}
    for i, ((frame, kind), row) in enumerate(zip(expected, rows), 1):
        t = accepted[frame]
        facts = (t.speed_tenths, t.speed_limit, int(t.doors_open), None, None)
        if kind == 1:
            age = row[8]
            require(type(age) is int and 1500 <= age <= 2000, "Unexpected timeout age")
            facts = (None, None, None, age, 1500)
        compare(row, (run, str(i), session, frame, kind, *facts), f"SQLite event {i}")
    return run


def observe(name, window, port, sender, duration, initial, log):
    deadline = time.monotonic() + duration + 5
    samples = [initial]
    key, changed, captured = appearance(name, initial["status"]), 0, True
    while True:
        done = sender.poll() is not None
        body = status(port)
        ns = time.monotonic_ns()
        sample = dict(ns=ns, status=body)
        view = appearance(name, body)
        if key != view:
            key, changed, captured = view, ns, False
        if window is not None and not captured and ns - changed >= 50_000_000:
            sample["screen"] = screen_state(window)
            captured = True
        samples.append(sample)
        print(json.dumps(sample), file=log)
        if done:
            require(sender.returncode == 0, "Simulator failed")
            # The only final zero is frame 59. A late REST update can leave
            # less than 50 ms until sender exit. Keep the same deadline.
            if name != "trip" or (body["frame"] == 59 and (window is None or captured)):
                return samples
        require(time.monotonic() < deadline, "Simulator timed out")
        # The server closes each connection. Bound offscreen TCP use to
        # at most 50 requests/s while sampling every 100 ms state.
        time.sleep(0.020 if window is None else 0.015)


@contextmanager
def panel_window_or_offscreen(screen, binary, db, name, session, udp, http):
    trace = db.parent / "panel.log"
    if screen is None:
        from accept_ports import expect, panel as start_panel, wait_database

        # Wait for PG-READY after Qt startup, then verify both sockets by PID.
        with start_panel(binary, db, udp, http, session=session, trace=trace) as panel:
            expect(panel, udp, http)
            yield None
            # In short runs the first commit may still be pending.
            wait_database(panel, db, 0, *(frame for frame, _ in EVENTS[name]))
            require(panel.poll() is None, "Panel exited before forced stop")
        return

    from Xlib import X
    from Xlib.protocol.event import ClientMessage

    with trace.open("xb") as log, process(
            binary, "--database", db, "--session", str(session), "--udp-port", str(udp),
            "--http-port", str(http), stdout=log, stderr=subprocess.STDOUT) as panel:
        window = panel_window(screen, panel)
        yield window
        window.send_event(ClientMessage(window=window, client_type=screen.intern_atom("WM_PROTOCOLS"),
                          data=(32, [screen.intern_atom("WM_DELETE_WINDOW"), X.CurrentTime, 0, 0, 0])))
        screen.flush()
        require(panel.wait(timeout=10) == 0, "Panel shutdown failed")


def run(screen, binary, work, name, session, udp, http):
    work.mkdir()
    db = work / "events.sqlite"
    plan = expected_steps(name)
    sender_log = work / "simulator.jsonl"
    with panel_window_or_offscreen(screen, binary, db, name, session, udp, http) as window:
        initial = dict(ns=time.monotonic_ns(), status=status(http))
        if screen is not None:
            initial["screen"] = screen_state(window)
        require(initial["status"]["connection"] == "waiting"
                and initial["status"]["sqlite"] == "ready"
                and initial["status"]["session"] == session, "Panel was not ready")
        with (work / "panel.jsonl").open("x") as observations, sender_log.open("xb") as output:
            print(json.dumps(initial), file=observations)
            with process(sys.executable, SIMULATOR, "--scenario", name, "--session", str(session),
                         "--port", str(udp), stdout=output) as sender:
                samples = observe(name, window, http, sender, len(plan) / 10, initial, observations)
    connection = sqlite3.connect(db.as_uri() + "?mode=ro", uri=True)
    try:
        rows = connection.execute(
            "SELECT hex(run),sequence,session,frame,kind,speed,speed_limit,doors,age,threshold "
            "FROM events ORDER BY id").fetchall()
    finally:
        connection.close()
    steps = [json.loads(line) for line in sender_log.read_text().splitlines()]
    sequence = check_sender(plan, steps, session)
    check_panel(name, plan, steps, session, samples, offscreen=screen is None)
    run_id = check_events(name, plan, session, rows)
    result = dict(scenario=name, session=session, udp=udp, http=http, steps=len(steps),
                  mode="offscreen" if screen is None else "xvfb",
                  sent=sum(p is not None for p in sequence), final=samples[-1]["status"], events=rows)
    return sequence, run_id, result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("destination", type=Path)
    parser.add_argument("--offscreen", action="store_true",
                        help="Check UDP, REST and SQLite without pixels or graceful shutdown")
    args = parser.parse_args()
    dest = args.destination.resolve()
    dest.mkdir(mode=0o700, parents=True)
    os.environ.update(QT_QUICK_BACKEND="software", QT_SCALE_FACTOR="1",
                      QT_SCREEN_SCALE_FACTORS="1", QT_FONT_DPI="96")
    if args.offscreen:
        os.environ["QT_QPA_PLATFORM"] = "offscreen"
        if os.name == "nt":
            os.environ["QT_QPA_FONTDIR"] = str(Path(os.environ["SYSTEMROOT"]) / "Fonts")
        screen = None
    else:
        from Xlib import display

        os.environ["QT_QPA_PLATFORM"] = "xcb"
        screen = display.Display()
    results, runs = [], set()
    try:
        for name in EVENTS:
            udp, http = free_port(socket.SOCK_DGRAM), free_port(socket.SOCK_STREAM)
            sequences = []
            for number in (1, 2):
                session = 1001 + len(results)
                work = dest / f"{name}-{number}"
                print(f"{work.name}: session {session}", flush=True)
                sequence, run_id, result = run(screen, args.binary.resolve(), work, name, session, udp, http)
                require(run_id not in runs, "Reused SQLite run id")
                runs.add(run_id)
                sequences.append(sequence)
                results.append(result)
            compare(*sequences, f"Different packet sequences for {name}")
    finally:
        if screen is not None:
            screen.close()
    (dest / "results.json").write_text(json.dumps(results, indent=2) + "\n")
    print(f"{len(results)} runs verified. Report: {dest / 'results.json'}")


if __name__ == "__main__":
    main()
