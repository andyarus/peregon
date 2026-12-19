"""Compare the two T-22 panel runs after mapping their run IDs one to one."""

import json
import subprocess
import sys


def trace(binary, run):
    result = subprocess.run([binary], stdout=subprocess.PIPE, check=True)
    steps = []
    for line in result.stdout.splitlines():
        step = json.loads(line)
        for row in step[-1]:
            if row["key"] != f'{run}/{row["sequence"]}':
                raise ValueError(f"Unexpected event key in {binary}: {row['key']}")
            row["key"] = row["sequence"]
        steps.append(step)
    if not steps or not steps[-1][-1]:
        raise ValueError(f"Empty trace or journal in {binary}")
    return steps


if __name__ == "__main__":
    direct = trace(sys.argv[1], "01000000-0000-0000-0000-000000000000")
    udp = trace(sys.argv[2], "02000000-0000-0000-0000-000000000000")
    for index, (a, b) in enumerate(zip(direct, udp, strict=True)):
        if a != b:
            raise ValueError(f"Step {index} differs: {a!r} != {b!r}")
