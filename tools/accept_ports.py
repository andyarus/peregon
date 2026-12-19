"""T-13. Exercise separate local panel processes and an explicitly shared UDP socket."""

import argparse
from contextlib import contextmanager
import errno
import http.client as http_client
import json
import os
from pathlib import Path
import socket
import sqlite3
import subprocess
import sys
import tempfile
import time

import psutil

from record_demo import check, free_port, process, status

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "simulator"))
from peregon_simulator import Telemetry, pack_frame

HOST = "127.0.0.1"


def bindings(child):
    check(child.poll() is None, "Panel exited unexpectedly")
    owner = psutil.Process(child.pid)
    inspect = owner.net_connections if hasattr(owner, "net_connections") else owner.connections
    found = []
    for entry in inspect(kind="inet"):
        if entry.type == socket.SOCK_DGRAM:
            kind = "udp"
        elif entry.status == psutil.CONN_LISTEN:
            kind = "http"
        else:
            continue
        found.append((kind, entry.laddr.ip, entry.laddr.port))
    return sorted(found)


def expect(child, udp=None, http=None):
    expected = sorted((name, HOST, port) for name, port in (("udp", udp), ("http", http)) if port)
    deadline = time.monotonic() + 12
    while True:
        actual = bindings(child)
        if actual == expected:
            break
        check(time.monotonic() < deadline, f"PID {child.pid}: {actual} instead of {expected}")
        time.sleep(0.05)
    # The HTTP thread can listen before the first snapshot is published.
    if http:
        while True:
            client = http_client.HTTPConnection(HOST, http, timeout=2)
            try:
                client.request("GET", "/api/v1/status")
                response = client.getresponse()
                response.read()
                if response.status == 200:
                    break
                check(response.status == 503 and time.monotonic() < deadline, "HTTP startup failed")
            finally:
                client.close()
            time.sleep(0.05)
    check(bindings(child) == expected, "Bindings changed after startup")
    print(json.dumps({"pid": child.pid, "bindings": actual}), flush=True)


def error_status(port):
    data = status(port)
    check(data["connection"] == "input_error" and data["readings"] is None
          and data["frame"] is None and data["age_ms"] is None
          and data["accepted_frames"] == 0, "Conflict suppressed or stale readings exposed")


def send(udp, number):
    payload = pack_frame(number, 1, Telemetry(420, 60, 0, 480, 3100, 850))
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as out:
        check(out.sendto(payload, (HOST, udp)) == len(payload), "Short datagram")


def exchange(udp, http, number):
    send(udp, number)
    deadline = time.monotonic() + 1
    while True:
        data = status(http)
        if data["frame"] == number:
            break
        check(time.monotonic() < deadline, f"Missing frame {number}")
        time.sleep(0.01)
    check(data["connection"] == "live" and data["accepted_frames"] == number
          and data["readings"]["speed_tenths_kmh"] == 420, "Missing or stolen datagram")


def verify_requests(http):
    before = status(http)
    for verb, path, expected in (("POST", "/api/v1/status", 405), ("GET", "/unknown", 404)):
        client = http_client.HTTPConnection(HOST, http, timeout=2)
        try:
            client.request(verb, path)
            response = client.getresponse()
            check(response.status == expected, f"{verb} {path} returned {response.status}")
            response.read()
        finally:
            client.close()
    check(before == status(http) and before["connection"] == "waiting", "HTTP mutated idle status")


@contextmanager
def panel(binary, db, udp, http, defaults=False, *, busy_udp=False, busy_http=False, session=None):
    ports = [] if defaults else ["--udp-port", str(udp), "--http-port", str(http)]
    if session is not None:
        ports.extend(["--session", str(session)])
    trace = db.with_suffix(".log")
    env = dict(os.environ, PEREGON_TRACE_BIND="1")
    with trace.open("xb") as log, process(binary, "--database", db, *ports, env=env, stderr=log) as child:
        deadline = time.monotonic() + 12
        # SQLite schema creation precedes socket startup. Wait for this
        # process to finish both attempts, even when no socket is expected.
        while True:
            check(child.poll() is None, "Panel exited during startup")
            lines = trace.read_bytes().decode("utf-8", errors="replace").split("\n")[:-1]
            marks = [line.rstrip("\r") for line in lines if line.startswith("PG-")]
            if any(line.startswith("PG-READY ") for line in marks):
                break
            check(time.monotonic() < deadline, "No completed panel startup")
            time.sleep(0.05)
        # QAbstractSocket::DontShareAddress is 0x02, without ReuseAddressHint.
        check(marks == [f"PG-BIND address={HOST} port={udp} flags=2",
                        f"PG-READY udp={0 if busy_udp else udp} http={0 if busy_http else http}"],
              f"Unexpected bind trace: {marks}")
        print(json.dumps({"pid": child.pid, "startup": marks}), flush=True)
        yield child


def shared_attempt(shared, udp):
    shared.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    check(shared.getsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR) != 0, "Sharing not enabled")
    try:
        shared.bind((HOST, udp))
    except OSError as error:
        # Windows may report WSAEACCES for a socket protected by SO_EXCLUSIVEADDRUSE.
        check(error.errno == errno.EADDRINUSE or getattr(error, "winerror", None) in (10048, 10013),
              f"Unexpected bind error: {error}")
        return
    raise RuntimeError("Shared socket stole the panel's UDP port")


def wait_database(child, db, frame=None):
    deadline = time.monotonic() + 12
    while time.monotonic() < deadline:
        check(child.poll() is None, "Unexpected panel exit")
        if db.is_file():
            try:
                conn = sqlite3.connect(db.as_uri() + "?mode=ro", uri=True, timeout=0.2)
                try:
                    rows = conn.execute("SELECT frame FROM events ORDER BY id").fetchall()
                    if (frame is None and not rows) or (frame is not None and rows == [(frame,)]):
                        return
                finally:
                    conn.close()
            except sqlite3.OperationalError:
                pass  # The worker may still be creating the schema or committing.
        time.sleep(0.05)
    raise RuntimeError("Missing expected SQLite state")


def run(binary, work, defaults):
    udp = 45454 if defaults else free_port(socket.SOCK_DGRAM)
    http = 45455 if defaults else free_port(socket.SOCK_STREAM)
    token = "default" if defaults else "custom"
    print(token, udp, http, flush=True)

    # Occupy both ports before startup, then release just UDP. Confirm that
    # an HTTP failure cannot prevent a real UDP event from reaching disk.
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as held:
        if os.name == "nt":
            held.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        else:
            held.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        held.bind((HOST, http))
        held.listen()
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as busy:
            busy.bind((HOST, udp))
            db = work / "both.sqlite"
            with panel(binary, db, udp, http, defaults, busy_udp=True, busy_http=True) as child:
                wait_database(child, db)
                expect(child)
        db = work / "http.sqlite"
        with panel(binary, db, udp, http, defaults, busy_http=True) as child:
            expect(child, udp)
            send(udp, 1)
            wait_database(child, db, 1)

    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as shared:
        with panel(binary, work / "first.sqlite", udp, http, defaults) as first:
            expect(first, udp, http)
            verify_requests(http)
            exchange(udp, http, 1)
            other = free_port(socket.SOCK_STREAM)
            with panel(binary, work / "second.sqlite", udp, other, busy_udp=True) as second:
                expect(second, http=other)
                error_status(other)
                exchange(udp, http, 2)
                shared_attempt(shared, udp)
                exchange(udp, http, 3)
                expect(first, udp, http)
            exchange(udp, http, 4)

        shared.bind((HOST, udp))
        check(shared.getsockname() == (HOST, udp), "Cannot reuse released port")
        with panel(binary, work / "reverse.sqlite", udp, http, defaults, busy_udp=True) as reverse:
            expect(reverse, http=http)
            error_status(http)
    with panel(binary, work / "restart.sqlite", udp, http, defaults) as child:
        expect(child, udp, http)
        exchange(udp, http, 1)
    print(token, "passed", flush=True)


def smoke(binary, work):
    udp = free_port(socket.SOCK_DGRAM)
    http = free_port(socket.SOCK_STREAM)
    observed = []
    # A GUI option parser must not swallow the panel's session argument.
    with process(binary, "--database", work / "invalid.sqlite", "--session", "0",
                 "--udp-port", str(udp), "--http-port", str(http)) as invalid:
        check(invalid.wait(timeout=8) == 2, "Invalid session was not rejected")
    # A token in the value position must remain the literal file name.
    with subprocess.Popen([binary, "--database", "--session", "--session", "1001", "--udp-port",
                           str(udp), "--http-port", str(http)], cwd=work, stdin=subprocess.DEVNULL) as literal:
        try:
            expect(literal, udp, http)
            check(status(http)["session"] == 1001, "Session following a file name was lost")
            wait_database(literal, work / "--session")
        finally:
            if literal.poll() is None:
                literal.kill()
    with panel(binary, work / "smoke.sqlite", udp, http, session=65535) as child:
        expect(child, udp, http)
        initial = status(http)
        check(initial["connection"] == "waiting" and initial["session"] == 65535,
              "Expected a fresh panel in the selected session")
        with process(sys.executable, ROOT / "simulator/peregon_simulator.py", "--scenario",
                     "disconnect", "--port", str(udp), "--session", "65535", "--quiet") as sender:
            deadline = time.monotonic() + 15
            while True:
                done = sender.poll() is not None
                data = status(http)
                check(data["session"] == 65535, "Unexpected session change")
                state = data["connection"]
                if not observed or state != observed[-1]:
                    if state == "live":
                        check(data["readings"]["speed_tenths_kmh"] == 420, "Unexpected telemetry")
                    else:
                        check(data["readings"] is None, "Stale readings")
                    print(state, data["frame"], data["accepted_frames"], flush=True)
                    observed.append(state)
                if done:
                    break
                check(time.monotonic() < deadline, "Simulator timed out")
                time.sleep(0.05)
            if observed[:1] == ["waiting"]:
                observed.pop(0)
            check(sender.returncode == 0 and observed == ["live", "lost", "live"]
                  and data["accepted_frames"] == 20 and data["frame"] == 19,
                  "Missing connection, outage or recovery")
    print("disconnect passed", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        smoke(args.binary.resolve(strict=True), Path(directory).resolve())
    for defaults in (True, False):
        with tempfile.TemporaryDirectory() as directory:
            run(args.binary.resolve(strict=True), Path(directory).resolve(), defaults)


if __name__ == "__main__":
    main()
