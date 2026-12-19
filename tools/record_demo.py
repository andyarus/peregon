"""Record the real Linux panel and UDP simulator on a private Xvfb display (T-18)."""

import argparse
from contextlib import contextmanager
from fractions import Fraction
import http.client
import json
import os
from pathlib import Path
import platform
import socket
import sqlite3
import subprocess
import sys
from tempfile import TemporaryDirectory
import time

from demo_checks import verify_run

ROOT = Path(__file__).resolve().parents[1]
CLOCK = time.monotonic


def check(ok, message):
    if not ok:
        raise RuntimeError(message)


def output(*args):
    return subprocess.check_output(args, cwd=ROOT, timeout=60)


def free_port(kind):
    with socket.socket(socket.AF_INET, kind) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def status(port):
    client = http.client.HTTPConnection("127.0.0.1", port, timeout=1)
    try:
        client.request("GET", "/api/v1/status")
        reply = client.getresponse()
        check(reply.status == 200, f"HTTP {reply.status}")
        return json.loads(reply.read())
    finally:
        client.close()


@contextmanager
def process(*args, **options):
    with subprocess.Popen(args, cwd=ROOT, stdin=subprocess.DEVNULL, **options) as child:
        try:
            yield child
        finally:
            if child.poll() is None:
                child.kill()


def panel_window(display, panel):
    from Xlib import X, Xatom
    pid = display.intern_atom("_NET_WM_PID")
    deadline = CLOCK() + 10
    while CLOCK() < deadline:
        check(panel.poll() is None, "Panel exited before the first image")
        for window in display.screen().root.query_tree().children:
            if window.get_attributes().map_state != X.IsViewable:
                continue
            process_id = window.get_full_property(pid, Xatom.CARDINAL)
            if process_id and process_id.value[0] == panel.pid:
                window.configure(x=0, y=0, width=1920, height=1080)
                display.sync()
                time.sleep(0.5)
                g = window.get_geometry()
                check((g.x, g.y, g.width, g.height) == (0, 0, 1920, 1080), "Wrong geometry")
                return window
        time.sleep(0.05)
    raise RuntimeError("Panel was never exposed")


def click(display, window, x, y):
    from Xlib import X
    from Xlib.ext import xtest
    window.warp_pointer(x, y)
    display.sync()
    xtest.fake_input(display, X.ButtonPress, 1)
    xtest.fake_input(display, X.ButtonRelease, 1)
    display.sync()


def capture(display, window, udp, http_port, work):
    movie = work / "demo.mp4"
    progress = work / "progress"
    log = work / "simulator.jsonl"
    samples, actions = {}, {}
    with process("ffmpeg", "-nostdin", "-loglevel", "error", "-n", "-f", "x11grab",
                 "-framerate", "25", "-video_size", "1920x1080", "-draw_mouse", "0",
                 "-probesize", "32", "-i", os.environ["DISPLAY"], "-an", "-vf", "fps=25",
                 "-frames:v", "1500", "-c:v", "libx264", "-preset", "ultrafast", "-threads", "2",
                 "-crf", "17", "-pix_fmt", "yuv420p", "-movflags", "+faststart",
                 "-stats_period", "0.1", "-progress", progress, movie) as recorder:
        deadline = CLOCK() + 5
        while not progress.exists() or "frame=" not in progress.read_text():
            check(recorder.poll() is None and CLOCK() < deadline, "Cannot start recording")
            time.sleep(0.01)
        start = CLOCK()
        with log.open("xb") as stream, process(
                sys.executable, ROOT / "simulator/peregon_simulator.py",
                "--scenario", "demo", "--session", "1", "--port", str(udp), stdout=stream) as sender:
            for second in (1, 3, 15, 21, 31, 35, 37, 39, 45, 56, 59):
                time.sleep(max(0, start + second - CLOCK()))
                check(recorder.poll() is None and sender.poll() is None, "Early exit")
                if second in (31, 39):
                    click(display, window, *((736, 804) if second == 31 else (1636, 36)))
                    actions[second] = round(CLOCK() - start, 3)
                if second != 39:
                    samples[second] = status(http_port)
                check(CLOCK() - start - second < 0.5, f"Late action at {second} s")
            check(sender.wait(timeout=5) == 0, "Simulator failed")
        check(recorder.wait(timeout=10) == 0, "Encoder failed")
    steps = [json.loads(line) for line in log.read_text().splitlines()]
    return steps, samples, actions


def verify_movie(movie):
    info = json.loads(output("ffprobe", "-v", "error", "-count_frames", "-show_entries",
                             "stream=width,height,codec_name,avg_frame_rate,duration,nb_read_frames",
                             "-of", "json", movie))
    stream, = info["streams"]
    check(stream["codec_name"] == "h264" and (stream["width"], stream["height"]) == (1920, 1080)
          and Fraction(stream["avg_frame_rate"]) == 25 and int(stream["nb_read_frames"]) == 1500
          and Fraction(stream["duration"]) == 60, "Unexpected video format or duration")

    def crop(second, area):
        return output("ffmpeg", "-v", "error", "-ss", str(second), "-i", movie, "-frames:v", "1",
                      "-vf", "crop=" + area, "-pix_fmt", "gray", "-f", "rawvideo", "-")

    # Check the encoded frames, including the visibly selected second event
    # as newer loss and recovery rows appear above it in the current journal.
    def heading(second):
        pixels = crop(second, "480:60:1040:568")
        check(len(pixels) == 480 * 60, "Missing video frame")
        return {i for i, value in enumerate(pixels) if value > 120}

    first = heading(31.7)
    check(len(first) > 300, "No visible card heading")
    for second, row in ((31.7, 1), (35, 2), (37.5, 3), (38.6, 3)):
        check(len(first ^ heading(second)) < len(first) * 0.15, "Card heading changed")
        strip = crop(second, "64:208:904:562")
        check(len(strip) == 64 * 208, "Missing journal rows")
        levels = [sum(strip[(52*i+30)*64:(52*i+42)*64]) / (12*64) for i in range(4)]
        check(all(levels[row] > value + 12 for i, value in enumerate(levels) if i != row),
              f"Wrong selection at {second} s: {levels}")
    for second in (30.5, 39.7):
        check(len(first ^ heading(second)) > len(first) * 0.5, "Screen did not change")
    return stream


def run():
    from Xlib import X, display
    from Xlib.protocol.event import ClientMessage
    binary, dest, revision = sys.argv[1:]
    dest = Path(dest)
    screen = display.Display()
    udp, tcp = free_port(socket.SOCK_DGRAM), free_port(socket.SOCK_STREAM)
    with TemporaryDirectory(dir=dest) as directory:
        work = Path(directory)
        db = work / "events.sqlite"
        with process(binary, "--database", db, "--session", "1", "--udp-port", str(udp),
                     "--http-port", str(tcp)) as panel:
            window = panel_window(screen, panel)
            initial = status(tcp)
            check(initial["connection"] == "waiting" and initial["accepted_frames"] == 0
                  and initial["sqlite"] == "ready", "Expected an empty panel and a fresh database")
            steps, snapshots, actions = capture(screen, window, udp, tcp, work)
            final = status(tcp)
            check(final["accepted_frames"] == 540 and final["frame"] == 539, "Missing frames")
            close = ClientMessage(
                window=window, client_type=screen.intern_atom("WM_PROTOCOLS"),
                data=(32, [screen.intern_atom("WM_DELETE_WINDOW"), X.CurrentTime, 0, 0, 0]))
            window.send_event(close)
            screen.flush()
            check(panel.wait(timeout=10) == 0, "Panel shutdown failed")
        screen.close()
        connection = sqlite3.connect(db.as_uri() + "?mode=ro", uri=True)
        try:
            rows = connection.execute(
                "SELECT hex(run),sequence,session,frame,kind,speed,speed_limit,doors,age,threshold "
                "FROM events ORDER BY id").fetchall()
        finally:
            connection.close()
        verify_run(steps, snapshots, rows)
        video = verify_movie(work / "demo.mp4")
        report = dict(revision=revision, platform=platform.freedesktop_os_release()["PRETTY_NAME"],
                      machine=platform.machine(), cpu_count=os.cpu_count(), python=platform.python_version(),
                      qt="6.8.3 (CMake EXACT)", build="Release",
                      source_tree=output("git", "rev-parse", "HEAD^{tree}").decode().strip(),
                      cmake=output("cmake", "--version").decode().splitlines()[0],
                      ffmpeg=output("ffmpeg", "-version").decode().splitlines()[0],
                      display="Xvfb 1920x1080x24 96 dpi, Qt Quick software, scale 1",
                      video=video, actions=actions, snapshots=snapshots, final=final, events=rows)
        (work / "demo.json").write_text(json.dumps(report, indent=2) + "\n")
        check(output("git", "rev-parse", "HEAD").decode().strip() == revision
              and not output("git", "status", "--porcelain", "--untracked-files=no"),
              "Source changed during capture")
        for name in ("simulator.jsonl", "demo.json", "demo.mp4"):
            (work / name).rename(dest / name)
        print(revision, video, "540 frames, 5 events, 2 clicks")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("destination", type=Path)
    args = parser.parse_args()
    check(not output("git", "status", "--porcelain", "--untracked-files=no"),
          "Commit or discard local edits before recording")
    revision = output("git", "rev-parse", "HEAD").decode().strip()
    args.destination.mkdir(mode=0o700)
    env = dict(os.environ, QT_QPA_PLATFORM="xcb", QT_QUICK_BACKEND="software",
               QT_SCALE_FACTOR="1", QT_SCREEN_SCALE_FACTORS="1", QT_FONT_DPI="96")
    env.pop("DISPLAY", None)
    env.pop("WAYLAND_DISPLAY", None)
    with TemporaryDirectory() as build:
        subprocess.run(["cmake", "-S", ROOT, "-B", build, "-DCMAKE_BUILD_TYPE=Release",
                        "-DBUILD_TESTING=OFF"], check=True)
        subprocess.run(["cmake", "--build", build, "--parallel", "2", "--target", "peregon"],
                       check=True)
        check(output("git", "rev-parse", "HEAD").decode().strip() == revision
              and not output("git", "status", "--porcelain", "--untracked-files=no"),
              "Source changed during build")
        subprocess.run(["xvfb-run", "-a", "-s", "-screen 0 1920x1080x24 -nolisten tcp -dpi 96",
                        sys.executable, "-c", "from record_demo import run; run()",
                        Path(build) / "peregon", args.destination.resolve(), revision],
                       check=True, env=env, cwd=ROOT / "tools")


if __name__ == "__main__":
    main()
