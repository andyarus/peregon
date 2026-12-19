"""Compare the two T-22 panel runs after mapping their run IDs one to one."""

import argparse
import hashlib
import json
from pathlib import Path
import subprocess


def check_series(steps):
    # Each fresh model starts at time and revision zero. Check the paths
    # independently, so omitting a test from both binaries cannot pass.
    starts = [i for i, step in enumerate(steps) if step[0] == 0 and step[7]["revision"] == 0]
    # Ordinary, boundary, waiting/live failure, take, decode/accept at
    # 1499, 1500 and 2100 ms, then shutdown while still stalled.
    lengths = [85, 6, 68, 69, 4, 5, 5, 4, 4, 4, 4, 69]
    ends = starts[1:] + [len(steps)]
    if not starts or starts[0] != 0 or [b - a for a, b in zip(starts, ends)] != lengths:
        raise ValueError(f"Incomplete source trials at {starts} over {len(steps)} observations")


def trace(binary, run, destination):
    result = subprocess.run([binary], stdout=subprocess.PIPE, timeout=60, check=True)
    if destination:
        with destination.open("xb") as stream:
            stream.write(result.stdout)
    steps = []
    for line in result.stdout.splitlines():
        step = json.loads(line)
        for row in step[-1]:
            if row["key"] != f'{run}/{row["sequence"]}':
                raise ValueError(f"Unexpected event key in {binary}: {row['key']}")
            row["key"] = row["sequence"]
        steps.append(step)
    check_series(steps)
    if not steps[-1][-1]:
        raise ValueError(f"Empty trace or journal in {binary}")
    return steps, hashlib.sha256(result.stdout).hexdigest()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("direct")
    parser.add_argument("udp")
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    direct, first = trace(args.direct, "01000000-0000-0000-0000-000000000000",
                          args.output and args.output / "source-direct.log")
    udp, second = trace(args.udp, "02000000-0000-0000-0000-000000000000",
                        args.output and args.output / "source-udp.log")
    for index, (a, b) in enumerate(zip(direct, udp, strict=True)):
        if a != b:
            raise ValueError(f"Step {index} differs: {a!r} != {b!r}")
    print(f"PASS sources steps={len(direct)} direct={first} udp={second}")
