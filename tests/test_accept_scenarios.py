"""Offline negative controls for T-10 evidence. No Qt, display or network needed."""

from io import StringIO
from pathlib import Path
import sys
import unittest
from unittest.mock import MagicMock, patch

from simulator import peregon_simulator as sim
from tools.accept_scenarios import (EVENTS, check_events, check_panel, check_sender,
                                    expected_steps, observe, panel_window_or_offscreen, REJECTIONS)


def example(name, session=7):
    steps = []
    with patch.object(sim, "time") as clock, patch.object(sim.socket, "socket") as udp:
        clock.monotonic_ns.return_value = 1_000_000_000

        def sleep(seconds):
            clock.monotonic_ns.return_value += round(seconds * 1e9)

        clock.sleep.side_effect = sleep
        udp.return_value.__enter__.return_value.sendto.return_value = 24
        sim.run(sim.scenario_steps(name), session=session, host="127.0.0.1",
                port=45454, log=steps.append)

    samples, rows = [], []
    rejected = dict.fromkeys(REJECTIONS.split(), 0)
    last = None
    speed = doors = False
    previous = "waiting"
    for i in range(-1, len(steps) + 1):
        ns = 1_000_000_000 + i * 100_000_000 + 20_000_000
        events = []
        if 0 <= i < len(steps) and steps[i]["kind"] == "sent":
            sent = steps[i]
            if sent["purpose"] in ("regular", "recovery"):
                last = sent
            else:
                key = {"bad-crc": "crc", "duplicate": "duplicate", "old": "old_or_ambiguous"}
                rejected[key[sent["purpose"]]] += 1
        frame = last["frame_number"] if last else None
        age = (ns - last["started_ns"]) // 1_000_000 if last else None
        connection = "waiting" if not last else "lost" if age >= 1500 else "live"
        readings = None
        if connection == "live":
            if previous != "live":
                events.append(0 if previous == "waiting" else 2)
            readings = {k: last[k] for k in ("effort_percent", "pressure_kpa", "voltage_v",
                                             "distance_m", "doors_open")}
            readings.update(speed_tenths_kmh=last["speed_tenths"], speed_limit_kmh=last["speed_limit"])
            if doors != (last["doors_open"] and last["speed_tenths"] > 0):
                doors = not doors
                events.append(3 if doors else 4)
            if speed != (last["speed_tenths"] > last["speed_limit"] * 10 - 10 * speed):
                speed = not speed
                events.append(5 if speed else 6)
        elif connection == "lost" and previous != "lost":
            events.append(1)
        previous = connection
        for kind in events:
            facts = (None, None, None, age, 1500) if kind == 1 else (
                last["speed_tenths"], last["speed_limit"], int(last["doors_open"]), None, None)
            rows.append(("BA" * 16, str(len(rows) + 1), session, frame, kind, *facts))
        body = dict(revision=i + 1, session=session, frame=frame, age_ms=age, connection=connection,
                    readings=readings, rejected=rejected.copy(), accepted_frames=frame + 1 if last else 0,
                    alarms=dict(speed="active" if speed else "inactive", doors="active" if doors else "inactive"),
                    sqlite="ready", input_fault=False, discarded_after_pause=0, source_errors=0,
                    discarded_after_error=0, unsaved_events=0)
        pixels = str(last["speed_tenths"]) if readings else "dash"
        screen = dict(speed=pixels, speed_chip="21394a" if speed else "3a2a19",
                      doors_chip="21394a" if doors else "3a2a19")
        samples.append(dict(ns=ns, status=body, screen=screen))
    return steps, samples, rows


class AcceptanceTest(unittest.TestCase):
    def test_both_sessions(self):
        self.assertEqual(set(EVENTS), set(sim.SCENARIOS))
        for name in EVENTS:
            with self.subTest(name=name):
                sequences = []
                plan = expected_steps(name)
                for session in (7, 8):
                    steps, samples, rows = example(name, session)
                    sequences.append(check_sender(plan, steps, session))
                    check_panel(name, plan, steps, session, samples)
                    check_events(name, plan, session, rows)
                    for sample in samples:
                        sample.pop("screen")
                    check_panel(name, plan, steps, session, samples, offscreen=True)
                    with self.assertRaises(ValueError):
                        check_panel(name, plan, steps, session, samples)
                self.assertEqual(*sequences)

    def test_trip_requires_motion_and_return_on_screen(self):
        steps, samples, _ = example("trip")
        plan = expected_steps("trip")
        # One image per phase, including the initial dash.
        for i, sample in enumerate(samples):
            if i not in (0, 4, 26, 60):
                sample.pop("screen")
        check_panel("trip", plan, steps, 7, samples)
        for i in (4, 26, 60):
            with self.subTest(missing=i):
                screen = samples[i].pop("screen")
                with self.assertRaises(ValueError):
                    check_panel("trip", plan, steps, 7, samples)
                samples[i]["screen"] = screen
        for i, other in ((26, 4), (60, 26)):
            frozen = samples[other]["screen"]["speed"]
            with self.subTest(frozen=i), patch.dict(samples[i]["screen"], speed=frozen):
                with self.assertRaisesRegex(ValueError, "Trip speed pixels"):
                    check_panel("trip", plan, steps, 7, samples)

    def test_trip_captures_once_per_phase_even_if_last_rest_update_is_late(self):
        steps, samples, _ = example("trip")
        # The last send may still be awaiting reception when the process exits.
        origin = steps[0]["scheduled_ns"]
        steps[-1].update(started_ns=origin + 5_990_000_000, finished_ns=origin + 5_991_000_000)
        check_sender(expected_steps("trip"), steps, 7)
        samples[-2] = dict(ns=origin + 6_005_000_000,
                           status=dict(samples[-3]["status"], revision=60, age_ms=205))
        samples[-1]["status"].update(age_ms=30)
        samples.append(dict(ns=origin + 6_080_000_000,
                            status=dict(samples[-1]["status"], revision=62, age_ms=90)))
        sender = MagicMock(returncode=0)
        sender.poll.side_effect = [None] * 59 + [0, 0, 0]
        with patch("tools.accept_scenarios.time") as clock, patch("tools.accept_scenarios.status") as status, \
                patch("tools.accept_scenarios.screen_state") as capture:
            status.side_effect = [s["status"] for s in samples[1:]]
            clock.monotonic.return_value = 1
            clock.monotonic_ns.side_effect = [s["ns"] for s in samples[1:]]
            capture.side_effect = [samples[i]["screen"] for i in (2, 12, 61)]
            result = observe("trip", object(), 4011, sender, 6, samples[0], StringIO())
        self.assertEqual([s["status"]["frame"] for s in result if "screen" in s], [None, 1, 11, 59])
        check_panel("trip", expected_steps("trip"), steps, 7, result)

    def test_offscreen_waits_for_commits_before_stop(self):
        ports = MagicMock()
        child = ports.panel.return_value.__enter__.return_value
        child.poll.return_value = None
        db = Path("run/events.sqlite")
        with patch.dict(sys.modules, {"accept_ports": ports}):
            with panel_window_or_offscreen(None, "panel", db, "disconnect", 7, 4010, 4011) as window:
                self.assertIsNone(window)
                ports.expect.assert_called_once_with(child, 4010, 4011)
                ports.wait_database.assert_not_called()
            ports.wait_database.assert_called_once_with(child, db, 0, 9, 10)
            child.poll.return_value = 1
            with self.assertRaises(ValueError):
                with panel_window_or_offscreen(None, "panel", db, "errors", 8, 4010, 4011):
                    pass

    def test_offscreen_still_requires_every_rest_state(self):
        for name, index, field, bad in (("errors", 4, "age_ms", 0),
                                        ("disconnect", 30, "connection", "live"),
                                        ("overspeed", 14, "alarms", {}),
                                        ("demo", 420, "readings", None)):
            with self.subTest(name=name):
                plan = expected_steps(name)
                steps, samples, _ = example(name)
                for sample in samples:
                    sample.pop("screen")
                samples[index]["status"][field] = bad
                with self.assertRaises(ValueError):
                    check_panel(name, plan, steps, 7, samples, offscreen=True)
        steps, samples, _ = example("errors")
        for sample in samples:
            sample.pop("screen")
        with self.assertRaises(ValueError):
            check_panel("errors", expected_steps("errors"), steps, 7,
                        samples[:3] + samples[4:], offscreen=True)

    def test_corrupt_evidence(self):
        name = "errors"
        plan = expected_steps(name)
        steps, samples, rows = example(name)
        for obj, key, bad in (
            (steps[2], "payload_hex", "00"), (steps[0], "session", 8),
            (steps[0], "finished_ns", steps[1]["started_ns"]),
            (samples[2]["status"], "frame", 0),
            (samples[3]["status"]["readings"], "speed_tenths_kmh", 440),
            (samples[4]["status"]["rejected"], "duplicate", 0),
            (samples[4]["status"], "age_ms", 0),
            (samples[5]["status"]["rejected"], "old_or_ambiguous", 0),
            (samples[5]["status"], "source_errors", 1),
            (rows, 0, (*rows[0][:5], 430, *rows[0][6:])),
        ):
            with self.subTest(key=key):
                original, obj[key] = obj[key], bad
                with self.assertRaises(ValueError):
                    check_sender(plan, steps, 7)
                    check_panel(name, plan, steps, 7, samples)
                    check_events(name, plan, 7, rows)
                obj[key] = original
        with self.assertRaises(ValueError):
            check_panel(name, plan, steps, 7, samples[:3] + samples[4:])

    def test_alarm_and_outage(self):
        for name in ("overspeed", "doors", "disconnect"):
            steps, samples, rows = example(name)
            plan = expected_steps(name)
            with self.subTest(name=name), self.assertRaises(ValueError):
                check_events(name, plan, 7, rows + rows[1:2])
            for sample in samples[11:41]:
                sample.pop("screen")
            with self.subTest(name=name), self.assertRaises(ValueError):
                check_panel(name, plan, steps, 7, samples)
        steps, samples, rows = example("disconnect")
        samples[31]["screen"]["speed"] = "digits"
        with self.assertRaises(ValueError):
            check_panel("disconnect", expected_steps("disconnect"), steps, 7, samples)
        steps, samples, rows = example("doors")
        samples[15]["screen"]["doors_chip"] = "3a2a19"
        with self.assertRaises(ValueError):
            check_panel("doors", expected_steps("doors"), steps, 7, samples)
