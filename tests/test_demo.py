"""T-18 evidence checks with the simulator's JSONL producer and no network."""

import unittest
from unittest.mock import patch

from simulator import peregon_simulator as sim
from tools.demo_checks import verify_run


def example():
    steps = []
    with patch.object(sim, "time") as clock, patch.object(sim.socket, "socket") as udp:
        clock.monotonic_ns.return_value = 123456789

        def sleep(seconds):
            clock.monotonic_ns.return_value += round(seconds * 1e9)

        clock.sleep.side_effect = sleep
        udp.return_value.__enter__.return_value.sendto.return_value = 24
        sim.run(sim.scenario_steps("demo"), session=1, host="127.0.0.1", port=45454,
                log=steps.append)
    snapshots = {}
    for second in (1, 3, 15, 21, 31, 35, 37, 45, 56, 59):
        state = "waiting" if second == 1 else "lost" if second == 35 else "live"
        sent = [s for s in steps[:second * 10] if s["kind"] == "sent"]
        frame = sent[-1]["frame_number"] if sent else None
        readings = None
        if state == "live":
            last = sent[-1]
            readings = {k: last[k] for k in ("effort_percent", "pressure_kpa", "voltage_v",
                                             "distance_m", "doors_open")}
            readings.update(speed_tenths_kmh=last["speed_tenths"], speed_limit_kmh=last["speed_limit"])
        errors = "length signature version flags crc range session duplicate old_or_ambiguous"
        snapshots[second] = dict(
            revision=second * 40, session=1, frame=frame, connection=state, accepted_frames=len(sent),
            age_ms=second * 1000 - sent[-1]["step"] * 100 if sent else None, readings=readings,
            alarms=dict(speed="active" if second == 21 else "inactive", doors="inactive"),
            rejected=dict.fromkeys(errors.split(), 0), discarded_after_pause=0, source_errors=0,
            discarded_after_error=0, input_fault=False, unsaved_events=0, sqlite="ready")
    rows = []
    for i, (number, kind) in enumerate([(0, 0), (180, 5), (272, 6), (299, 1), (300, 2)], 1):
        s = sent[number]
        facts = (None, None, None, 1517, 1500) if kind == 1 else (
            s["speed_tenths"], s["speed_limit"], int(s["doors_open"]), None, None)
        rows.append(("A1" * 16, str(i), 1, number, kind, *facts))
    return steps, snapshots, rows


class DemoTest(unittest.TestCase):
    def test_real_log_format(self):
        steps, snapshots, rows = example()
        self.assertEqual(snapshots[59]["frame"], 529)
        verify_run(steps, snapshots, rows)

    def test_half_second_tolerance(self):
        steps, snapshots, rows = example()
        for frame in (525, 535, 524, 536):
            # The instruments are identical throughout this stop.
            snapshots[59].update(frame=frame, accepted_frames=frame + 1, age_ms=0)
            if 525 <= frame <= 535:
                verify_run(steps, snapshots, rows)
            else:
                with self.assertRaises(ValueError):
                    verify_run(steps, snapshots, rows)

    def test_bad_evidence(self):
        steps, snapshots, rows = example()
        for obj, key, bad in (
            (steps[321], "kind", "sent"), (steps[599], "kind", "missed"),
            (steps[100], "started_ns", steps[101]["started_ns"]),
            (steps[181], "payload_hex", "00"), (steps[360], "frame_number", 299),
            (snapshots[1], "readings", {}), (snapshots[21]["alarms"], "speed", "inactive"),
            (snapshots[35], "age_ms", 1499), (snapshots[35], "readings", snapshots[31]["readings"]),
            (snapshots[37], "connection", "lost"), (snapshots[45]["readings"], "effort_percent", 0),
            (snapshots[56]["readings"], "doors_open", 1), (snapshots[56]["alarms"], "doors", "active"),
            (snapshots[59], "frame", 539), (rows, 2, rows[1]), (rows, 3, (*rows[3][:8], 1499, 1500)),
        ):
            with self.subTest(key=key, bad=bad):
                original, obj[key] = obj[key], bad
                with self.assertRaises(ValueError):
                    verify_run(steps, snapshots, rows)
                obj[key] = original
        with self.assertRaises(ValueError):
            verify_run(steps, snapshots, rows[:-1])
