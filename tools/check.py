"""Build a clean Release panel and collect test, queue and load reports."""

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def plan(output, seconds, seed, *, windows):
    build = output / "build"
    binaries = build / "Release" if windows else build
    suffix = ".exe" if windows else ""
    python = sys.executable
    yield "configure", ["cmake", "-S", ".", "-B", str(build), "-DCMAKE_BUILD_TYPE=Release",
                        "-DBUILD_TESTING=ON", "-DPEREGON_WITH_GTEST=ON",
                        f"-DPython3_EXECUTABLE={python}",
                        f"-DCMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE={binaries}"]
    yield "build", ["cmake", "--build", str(build), "--config", "Release", "--parallel", "2"]
    for name in ("ctest", "demo", "accept*"):
        yield "unit-" + name.rstrip("*"), [python, "-m", "unittest", "discover", "-s", "tests",
                                           "-p", f"test_{name}.py"]
    yield "ctest", [python, "tools/run_tests.py", str(build), "--config", "Release"]
    for mode in ("idle", "busy", "refill", "pair", "rollback"):
        yield mode, [str(binaries / ("queue_acceptance_test" + suffix)), mode]
    yield "soak", [python, "tools/soak.py", "--panel", str(binaries / ("peregon" + suffix)),
                   "--output", str(output / "soak"), "--seconds", str(seconds), "--seed", str(seed)]


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True, help="New directory for this run")
    parser.add_argument("--seconds", type=int, default=1800, help="Below 1800 is a smoke run")
    parser.add_argument("--seed", type=int, default=38, help="Soak session seed. Fault lab uses 38.")
    args = parser.parse_args(argv)
    if not 1 <= args.seconds <= 0xffffffff // 10:
        parser.error("Invalid measurement duration")
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    env = dict(os.environ, QT_QPA_PLATFORM="offscreen", QT_QUICK_BACKEND="software",
               QT_SCALE_FACTOR="1", PYTHONUTF8="1")
    if os.name == "nt":
        env.setdefault("QT_QPA_FONTDIR", str(Path(env["SYSTEMROOT"]) / "Fonts"))
    result = dict(passed=False, seconds=args.seconds, mode="smoke" if args.seconds < 1800 else "soak",
                  seed=args.seed, steps={})
    report = output / "summary.json"

    def save():
        report.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")

    save()
    for name, command in plan(output, args.seconds, args.seed, windows=os.name == "nt"):
        log = output / (name + ".log")
        print(name, log, flush=True)
        with log.open("wb") as stream:
            try:
                rc = subprocess.call(command, cwd=ROOT, env=env, stdout=stream, stderr=subprocess.STDOUT)
            except OSError as error:
                stream.write(str(error).encode("utf-8"))
                rc = 1
        result["steps"][name] = rc
        save()
        if rc and name in ("configure", "build"):
            break
    result["passed"] = "soak" in result["steps"] and not any(result["steps"].values())
    save()
    print("PASS" if result["passed"] else "FAIL", result["mode"], report)
    return int(not result["passed"])


if __name__ == "__main__":
    sys.exit(main())
