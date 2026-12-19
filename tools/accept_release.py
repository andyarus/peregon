"""Run one Release acceptance group in isolation and preserve each observation."""

import argparse
from collections import Counter
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
GROUPS = ("instruments", "history", "services")
MINUTES = ("baseline", "baseline-small", "load", "dynamic", "dynamic-small")
HISTORY = ("history", "history-small", "outages", "outages-load")
QUEUE = ("idle", "busy", "refill", "pair", "rollback")


def git(*args):
    return subprocess.check_output(["git", *args], cwd=ROOT, text=True).strip()


def scenario_mode(group, scenarios, system):
    if group in ("services", "all"):
        if system == "nt":
            return "offscreen"
        if scenarios:
            return "xvfb"
    return None


def commands(group, binaries, output, scenarios):
    def binary(name):
        return binaries / (name + (".exe" if os.name == "nt" else ""))

    if group in ("instruments", "history"):
        for mode in MINUTES if group == "instruments" else HISTORY:
            yield mode, 180, [binary("panel_probe"), mode]
    else:
        yield "sources", 150, [sys.executable, ROOT / "tests/compare_sources.py",
                               binary("source_direct_test"), binary("source_udp_test"), "--output", output]
        yield "sources-http", 90, [binary("source_udp_test"), "--http"]
        yield "layout", 180, [binary("layout_test"), output / "layout"]
        yield "ports", 180, [sys.executable, ROOT / "tools/accept_ports.py", binary("peregon")]
        for case in QUEUE:
            yield "queue-" + case, 120, [binary("queue_acceptance_test"), case]
        mode = scenario_mode(group, scenarios, os.name)
        if mode:
            command = [sys.executable, ROOT / "tools/accept_scenarios.py", binary("peregon"),
                       output / "scenarios"]
            if mode == "offscreen":
                command.append("--offscreen")
            yield "scenarios-offscreen" if mode == "offscreen" else "scenarios", 360, command


def validate(name, log, output):
    lines = log.read_text(encoding="utf-8", errors="replace").splitlines()
    if name in ("load", "dynamic", "dynamic-small", "history", "history-small", "outages-load"):
        count, requests = (10, 140) if name == "outages-load" else (1, 1200)
        timings = [line for line in lines if line.startswith("http,")]
        if len(timings) != count:
            raise ValueError("Missing HTTP series")
        for line in timings:
            result = re.fullmatch(r"http,requests=(\d+),slot_us=50000,latest_write_us=(\d+)", line)
            if not result or int(result[1]) != requests or int(result[2]) >= 50_000:
                raise ValueError("Incomplete HTTP load")
    if name == "sources":
        summary, = [line for line in lines if line.startswith("PASS sources ")]
        match = re.fullmatch(r"PASS sources steps=([1-9]\d*) direct=([a-f0-9]{64}) udp=([a-f0-9]{64})", summary)
        if not match or int(match[1]) != 327 or match[2] == match[3]:
            raise ValueError("Missing complete, distinct source runs")
        for source, digest in zip(("direct", "udp"), match.groups()[1:], strict=True):
            raw = (output / f"source-{source}.log").read_bytes()
            if hashlib.sha256(raw).hexdigest() != digest or len(raw.splitlines()) != int(match[1]):
                raise ValueError(f"Missing steps or changed trace for {source}")
    elif name == "sources-http":
        steps = [json.loads(line) for line in lines if re.match(r"^\[\d+,", line)]
        if len(steps) != 137 or lines.count("PASS http replies=137 faults=130") != 1:
            raise ValueError("Incomplete HTTP trace")
        if any(not isinstance(step, list) or len(step) != 9 or not isinstance(step[7], dict) for step in steps):
            raise ValueError("Malformed HTTP observation")
        for live, run in enumerate((steps[:68], steps[68:])):
            stalled = [(s[0], s[7].get("source_errors"), s[7].get("connection"))
                       for s in run if s[7].get("input_fault") is True]
            expected = [(25 * n, n + 1, ("live" if n < 60 else "lost") if live else "waiting")
                        for n in range(65)]
            last = run[-1][7]
            if (stalled != expected or last.get("frame") != 43 or last.get("connection") != "live"
                    or last.get("input_fault") is not False or last.get("discarded_after_error") != 1):
                raise ValueError("Missing HTTP observations during input failure or recovery")
    elif name == "layout":
        folder = output / "layout"
        files = {f.stem for f in folder.glob("*.png") if f.stat().st_size}
        sizes = {f.stem for f in folder.glob("*.json") if json.loads(f.read_bytes())}
        if len(files) != 96 or files != sizes:
            raise ValueError("Expected 96 matching images and geometry reports")
    elif name.startswith("queue-"):
        totals = "rows=257 unsaved=2" if name == "queue-rollback" else "rows=258 unsaved=1"
        attempts = [tuple(map(int, line.split(","))) for line in lines if re.match(r"^\d+,", line)]
        if (f"PASS queue {name[6:]} {totals}" not in lines or len(attempts) != 259
                or any(len(row) != 6 or row[:2] != (n, n + 1) or row[5] != int(n != 257)
                       or not 1 <= row[4] <= 256 for n, row in enumerate(attempts))):
            raise ValueError("Incomplete queue results")
    elif name == "ports":
        if not {"disconnect passed", "default passed", "custom passed"}.issubset(lines):
            raise ValueError("Missing port configuration")
    elif name.startswith("outages"):
        if name == "outages-load":
            spans = [line for line in lines if line.startswith("coverage,")]
            if len(spans) != 10:
                raise ValueError("Missing HTTP coverage")
            previous_end = -1
            for line in spans:
                span = re.fullmatch(
                    r"coverage,first_us=(\d+),insert_us=(\d+),lost_us=(\d+),frame5_us=(\d+),"
                    r"restored_us=(\d+),release_us=(\d+),last_us=(\d+)", line)
                if not span:
                    raise ValueError("Invalid HTTP coverage")
                first, insert, loss, frame, recovery, release, last = map(int, span.groups())
                # First and last starts belong to slots 0 and 139. Allow
                # equality at the microsecond limits after truncation.
                if not (previous_end < first < insert <= loss < frame <= recovery < release <= last
                        and release - insert >= 5_000_000 and 6_900_000 <= last - first <= 7_000_000):
                    raise ValueError("HTTP did not cover the delayed transaction")
                previous_end = last
        trials = [int(line.split(",")[1]) for line in lines if line.startswith("outage,")]
        if (trials != list(range(1, 11))
                or not any(line.startswith("outages=10 worst_us=") for line in lines)):
            raise ValueError("Incomplete outage series")
    elif name in MINUTES + HISTORY:
        frames = [tuple(map(int, line.split(",")[1:])) for line in lines if line.startswith("frame,")]
        if (len(frames) != 600 or any(len(row) != 4 or row[0] != i
                                      for i, row in enumerate(frames, 101))):
            raise ValueError("Incomplete minute")
        summary, = [line for line in lines if line.startswith("received=")]
        result = re.fullmatch(r"received=(\d+) timely=(\d+) held=(\d+) "
                              r"received_held=(\d+) timely_held=(\d+) pairs=(\d+)", summary)
        if not result:
            raise ValueError("Incomplete minute summary")
        received, timely, held, accepted, shown, pairs = map(int, result.groups())
        if (received != sum(row[2] >= 0 for row in frames) or received < 594 or not 570 <= timely <= received
                or not 0 <= pairs <= shown <= accepted <= held <= 600
                or (not name.startswith("baseline") and
                    (held < 49 or 100 * accepted < 99 * held or 100 * shown < 95 * held))
                or (name.startswith("dynamic") and pairs < 40)):
            raise ValueError("Minute thresholds not reached")
        if name.startswith("dynamic"):
            closing, = [line for line in lines if line.startswith("shutdown,")]
            counters = re.fullmatch(
                r"shutdown,pending=(\d+),queued=(\d+),saved=(\d+),elapsed_us=(\d+),"
                r"expired=0,visible=0,http_running=0,done=1,unsaved=0,sqlite=.+", closing)
            if not counters:
                raise ValueError("Missing successful shutdown")
            pending, queued, saved, elapsed = map(int, counters.groups())
            limit = 60_000_000 if pending > 2 else 10_000_000
            if not (0 < queued == saved and pending <= queued and elapsed < limit):
                raise ValueError("Incomplete or late SQLite confirmations")
        if name.startswith("history"):
            markers = ["history,action_us=", "history,inside_images=",
                       "history,id=121,sequence=2,frame=301,committed=1"]
            if name == "history":
                markers.append("history,pending=repeat/refresh/close/return-before/return-after/quit")
            if not all(any(line.startswith(m) for line in lines) for m in markers):
                raise ValueError("Missing history observations")
    elif name in ("scenarios", "scenarios-offscreen"):
        mode = "offscreen" if name == "scenarios-offscreen" else "xvfb"
        data = json.loads((output / "scenarios/results.json").read_bytes())
        if any(r.get("mode") != mode for r in data):
            raise ValueError("Wrong scenario mode")
        expected = {("trip", 60, 60), ("overspeed", 50, 50), ("doors", 50, 50),
                    ("disconnect", 50, 20), ("errors", 6, 6), ("demo", 600, 540)}
        counts = Counter((r.get("scenario"), r.get("steps"), r.get("sent")) for r in data)
        if (counts != {item: 2 for item in expected} or
                {r.get("session") for r in data} != set(range(1001, 1013))):
            raise ValueError("Missing scenario or duplicate session")
    elif name != "ctest":
        raise ValueError("Unknown check")


def execute(group, build, output, env, scenarios, report):
    binaries = build / "Release" if (build / "Release").is_dir() else build
    todo = []
    if group == "all":
        todo.append(("ctest", 900, [sys.executable, ROOT / "tools/run_tests.py",
                                    build, "--config", "Release"]))
    for key in GROUPS if group == "all" else (group,):
        todo.extend(commands(key, binaries, output, scenarios))
    for name, limit, command in todo:
        log = output / (name + ".log")
        result = report["checks"][name] = dict(passed=False)
        print("Running", name, flush=True)
        started = time.monotonic()
        try:
            for path in command:
                if isinstance(path, Path) and path.parent == binaries:
                    report["binaries"][path.name] = hashlib.sha256(path.read_bytes()).hexdigest()
            child = env
            if name in ("sources", "sources-http"):
                child = environment(dict(env, QT_QPA_PLATFORM="offscreen"), os.name)
                result["qpa"] = child["QT_QPA_PLATFORM"]
            with log.open("xb") as stream:
                subprocess.run(command, cwd=ROOT, env=child, timeout=limit, check=True,
                               stdin=subprocess.DEVNULL, stdout=stream, stderr=subprocess.STDOUT)
            validate(name, log, output)
            result["passed"] = True
        except (OSError, ValueError, subprocess.SubprocessError) as error:
            result["error"] = type(error).__name__
            print("Failed", name, str(error), flush=True)
            if log.exists():
                print(log.read_bytes()[-1300:].decode("utf-8", errors="replace"), flush=True)
        result["seconds"] = round(time.monotonic() - started, 3)
        save(report, output)


def save(report, output):
    (output / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")


def compile_release(group, build, output, env):
    targets = {"services": ["layout_test", "queue_acceptance_test", "peregon",
                            "source_direct_test", "source_udp_test"],
               "instruments": ["panel_probe"], "history": ["panel_probe"]}
    configure = ["cmake", "-S", ROOT, "-B", build, "-DCMAKE_BUILD_TYPE=Release",
                 "-DBUILD_TESTING=ON", "-DPEREGON_WITH_QT=ON"]
    make = ["cmake", "--build", build, "--config", "Release", "--parallel", "2"]
    if group in targets:
        make.extend(["--target", *targets[group]])
    for name, command in (("configure", configure), ("build", make)):
        print("Running", name, flush=True)
        log = output / (name + ".log")
        with log.open("xb") as stream:
            result = subprocess.run(command, cwd=ROOT, env=env, stdout=stream,
                                    stderr=subprocess.STDOUT, timeout=1200)
        if result.returncode:
            print(log.read_bytes()[-5000:].decode("utf-8", errors="replace"))
            result.check_returncode()


def clean():
    return not git("status", "--porcelain", "--untracked-files=normal")


def environment(parent, system):
    env = dict(parent, QT_QUICK_BACKEND="software", QT_SCALE_FACTOR="1",
               QT_SCREEN_SCALE_FACTORS="1", PYTHONUTF8="1")
    if system == "nt" and env.get("QT_QPA_PLATFORM") == "offscreen":
        # Python normalizes Windows environment keys to upper case. A
        # plain dict copy no longer supports case-insensitive lookups.
        env["QT_QPA_FONTDIR"] = str(Path(env["SYSTEMROOT"]) / "Fonts")
    return env


def main():
    import psutil

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("group", choices=(*GROUPS, "all"))
    parser.add_argument("output", type=Path)
    parser.add_argument("--scenarios", action="store_true", help="Also run T-10 on Linux/Xvfb")
    args = parser.parse_args()
    if args.scenarios and (args.group not in ("services", "all") or sys.platform != "linux"):
        parser.error("--scenarios requires Linux and services or all")
    output = args.output.resolve()
    revision = git("rev-parse", "HEAD")
    if not clean() or output.is_relative_to(ROOT):
        parser.error("Use a clean checkout and a new output path outside the checkout")
    output.mkdir(parents=True, exist_ok=False)
    env = environment(os.environ, os.name)
    mode = scenario_mode(args.group, args.scenarios, os.name)
    report = dict(group=args.group, scenarios=bool(mode), scenario_mode=mode, revision=revision,
                  source_tree=git("rev-parse", "HEAD^{tree}"), system=platform.platform(),
                  machine=platform.machine(), python=platform.python_version(),
                  cmake=subprocess.check_output(["cmake", "--version"], text=True).splitlines()[0],
                  qt="6.8.3", cpus=os.cpu_count(), memory_bytes=psutil.virtual_memory().total,
                  qpa=env.get("QT_QPA_PLATFORM", "default"), backend=env["QT_QUICK_BACKEND"],
                  scale=env["QT_SCALE_FACTOR"], started=datetime.now(timezone.utc).isoformat(),
                  binaries={}, checks={}, passed=False)
    if sys.platform == "linux":
        report["distribution"] = platform.freedesktop_os_release()["PRETTY_NAME"]
    save(report, output)
    with tempfile.TemporaryDirectory() as directory:
        build = Path(directory).resolve()
        compile_release(args.group, build, output, env)
        execute(args.group, build, output, env, args.scenarios, report)
    report["passed"] = (bool(report["checks"]) and all(c["passed"] for c in report["checks"].values())
                        and git("rev-parse", "HEAD") == revision and clean())
    report["finished"] = datetime.now(timezone.utc).isoformat()
    save(report, output)
    if not report["passed"]:
        raise SystemExit("Release evidence incomplete")


if __name__ == "__main__":
    main()
