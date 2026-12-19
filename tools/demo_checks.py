"""Cross-check T-18 sender timings, panel snapshots and the persisted event trace."""

import binascii
import json
import re
import struct


CHECKPOINTS = (1, 3, 15, 21, 31, 35, 37, 45, 56, 59)
TICK_NS = 100_000_000
REJECTIONS = "length signature version flags crc range session duplicate old_or_ambiguous"


def require(ok, message):
    if not ok:
        raise ValueError(message)


def compare(actual, expected, where):
    # Python equality alone would accept a false speed or numeric doors.
    require(json.dumps(actual, sort_keys=True) == json.dumps(expected, sort_keys=True), where)


def profile(i):
    """Speed, limit, effort and distance at an emitting tick."""
    if i < 50:
        return 0, 80, 0, 3000
    if i < 200:
        n = i - 50
        return round(720 * n / 149), 80, round(60 * n / 149), 3000 - 8 * n
    if i < 300:
        n = i - 200
        return 720 - round(140 * n / 99), 60, -20, 1800 - 5 * n
    if i < 400:
        return 580, 60, 0, 1300
    if i < 550:
        n = i - 400
        return 580 - round(580 * n / 149), 60, -60, max(0, 1300 - 9 * n)
    return 0, 60, 0, 0


def check_sender(steps):
    require(len(steps) == 600, "Expected 600 demo steps")
    origin = previous = steps[0]["scheduled_ns"]
    frames = []
    for i, step in enumerate(steps):
        due, start = origin + i * TICK_NS, step["started_ns"]
        where = f"Unexpected simulator record at step {i}"
        require(type(start) is int and type(due) is int and previous <= start
                and due <= start < due + TICK_NS, where)
        expected = dict(step=i, scheduled_ns=due, started_ns=start, kind="silence")
        previous = start
        if 20 <= i < 320 or i >= 360:
            previous = step["finished_ns"]
            require(type(previous) is int and start <= previous < due + TICK_NS, where)
            number, doors = len(frames), i >= 550
            speed, limit, effort, distance = profile(i)
            prefix = struct.pack("!2sBBIHHhHHHH", b"PG", 1, doors, number, speed, limit,
                                 effort, 480, 3100, distance, 1)
            payload = prefix + struct.pack("!H", binascii.crc_hqx(prefix, 0xffff))
            expected.update(kind="sent", finished_ns=previous, bytes_sent=24, session=1,
                            frame_number=number, purpose="regular", crc_valid=True,
                            payload_hex=payload.hex(), speed_tenths=speed, speed_limit=limit,
                            effort_percent=effort, pressure_kpa=480, voltage_v=3100,
                            distance_m=distance, doors_open=doors)
            frames.append((start - origin, dict(speed_tenths_kmh=speed, speed_limit_kmh=limit,
                           effort_percent=effort, pressure_kpa=480, voltage_v=3100,
                           distance_m=distance, doors_open=doors)))
        compare(step, expected, where)
    return frames


def check_status(snapshots, frames):
    require(set(snapshots) == set(CHECKPOINTS), "Wrong REST checkpoints")
    revision = -1
    for second in CHECKPOINTS:
        where = f"Unexpected REST status at {second} s"
        status = snapshots[second]
        require(type(status["revision"]) is int and status["revision"] > revision, where)
        revision = status["revision"]
        state = "waiting" if second == 1 else "lost" if second == 35 else "live"
        frame, age, readings = None, None, None
        if state != "waiting":
            frame, age = status["frame"], status["age_ms"]
            require(type(frame) is int and 0 <= frame < len(frames) and type(age) is int, where)
            sent_ns, values = frames[frame]
            delta = second * 1_000_000_000 - sent_ns
            require(abs(delta - age * 1_000_000) <= 500_000_000, where)
            if state == "lost":
                require(frame == 299 and age >= 1500, where)
            else:
                require(0 <= age <= 500 and abs(delta) <= 500_000_000, where)
                readings = values
        expected = dict(revision=revision, session=1, connection=state, frame=frame,
                        age_ms=age, readings=readings, accepted_frames=0 if frame is None else frame + 1,
                        alarms=dict(doors="inactive", speed="active" if second == 21 else "inactive"),
                        rejected=dict.fromkeys(REJECTIONS.split(), 0), discarded_after_pause=0,
                        source_errors=0, discarded_after_error=0, input_fault=False,
                        unsaved_events=0, sqlite="ready")
        compare(status, expected, where)


def verify_run(steps, snapshots, rows):
    """Raise ValueError on a missing, malformed or inconsistent observation."""
    try:
        check_status(snapshots, check_sender(steps))
        require(len(rows) == 5, "Expected exactly five SQLite events")
        run, age = rows[0][0], rows[3][8]
        require(re.fullmatch(r"[0-9A-F]{32}", run), "Invalid SQLite run identifier")
        require(type(age) is int and 1500 <= age <= 2000, "Unexpected timeout age")
        compare(rows, [
            (run, "1", 1, 0, 0, 0, 80, 0, None, None),
            (run, "2", 1, 180, 5, 720, 60, 0, None, None),
            (run, "3", 1, 272, 6, 590, 60, 0, None, None),
            (run, "4", 1, 299, 1, None, None, None, age, 1500),
            (run, "5", 1, 300, 2, 580, 60, 0, None, None),
        ], "Unexpected SQLite events")
    except (KeyError, TypeError, IndexError) as error:
        raise ValueError(f"Malformed demo observation: {error}") from error
