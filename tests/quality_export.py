"""T-24. Сверить обе проекции HTTP и экспорт при остановленных часах панели."""

import csv
import http.client
import json
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from tools import fault_lab


def get(port, resource):
    client = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
    try:
        client.request("GET", "/api/v1/" + resource)
        reply = client.getresponse()
        if reply.status != 200 or reply.getheader("Content-Type") != "application/json":
            raise AssertionError(f"{resource}: HTTP {reply.status}, {reply.getheader('Content-Type')}")
        return json.loads(reply.read())
    finally:
        client.close()


def compare(name, actual, expected):
    # В Python False == 0 и 1.0 == 1. В экспорте важны и типы значений.
    if json.dumps(actual, sort_keys=True) != json.dumps(expected, sort_keys=True):
        raise AssertionError(f"{name}: {actual!r} != {expected!r}")


def verify(port):
    status = get(port, "status")
    full = get(port, "quality")
    compare("status", status, {key: value for key, value in full.items() if key != "quality"})

    with tempfile.TemporaryDirectory() as work:
        directory = Path(work)
        fault_lab.export(port, directory)
        compare("JSON", json.loads((directory / "quality.json").read_text(encoding="utf-8")), full)
        with (directory / "quality.csv").open(encoding="utf-8", newline="") as stream:
            reader = csv.DictReader(stream)
            row, = reader
            if len(reader.fieldnames) != len(set(reader.fieldnames)):
                raise AssertionError("Повторяющиеся имена столбцов CSV")
        restored = {}
        for key, cell in row.items():
            field, dot, child = key.partition(".")
            if bool(dot) != isinstance(full[field], dict):
                raise AssertionError(f"Неверная структура столбца CSV: {key}")
            if dot:
                restored.setdefault(field, {})[child] = json.loads(cell)
            else:
                restored[field] = json.loads(cell)
        compare("CSV", restored, full)
    return full


if __name__ == "__main__":
    print(json.dumps(verify(int(sys.argv[1]))))
