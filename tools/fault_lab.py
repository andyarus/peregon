"""T-24 и T-25. Снимок диагностики или проверка панели через локальные UDP и HTTP."""

import argparse
import csv
import http.client
import json
import os
from pathlib import Path
import random
import socket
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from simulator.peregon_simulator import Telemetry, pack_frame

HOST = "127.0.0.1"
MS = 1_000_000
REASONS = "length signature version flags crc range session duplicate old_or_ambiguous".split()
STATUS_KEYS = set(("revision session frame connection age_ms readings alarms accepted_frames rejected "
                   "discarded_after_pause source_errors discarded_after_error input_fault unsaved_events "
                   "sqlite quality").split())
QUALITY_KEYS = set(("gaps gaps_saturated intervals min_ms max_ms last_ms recent_ms outages recoveries "
                    "last_outage_ms last_lost_frame last_restored_frame").split())


def check(ok, message):
    if not ok:
        raise ValueError(message)


def same_json(actual, expected):
    # В Python False == 0 == 0.0, в снимке различаем типы значений.
    return json.dumps(actual, sort_keys=True) == json.dumps(expected, sort_keys=True)


def make_plan(seed):
    """Исход каждой посылки задан в сценарии, независимо от решения приёмника."""
    rng = random.Random(seed)
    plan = {}

    def begin(name, session=38):
        steps = plan[name] = []
        foreign = 39 if session == 38 else 38
        rejected = dict.fromkeys(REASONS, 0)
        accepted = gaps = 0
        last = lost = restored = None

        def step(frame=None, delay=20, *, reject=None, skip=0):
            nonlocal accepted, gaps, last, lost, restored
            if frame is None:
                lost = last
            elif reject:
                rejected[reject] += 1
            else:
                accepted += 1
                last = frame
                gaps += skip
                if lost is not None and restored is None:
                    restored = frame
            state = "waiting" if not accepted else "lost" if frame is None else "live"
            quality = dict(gaps=gaps, gaps_saturated=False, intervals=max(0, accepted - 1),
                           outages=int(lost is not None), recoveries=int(restored is not None),
                           last_lost_frame=lost, last_restored_frame=restored)
            expected = dict(session=session, connection=state, frame=last, accepted_frames=accepted,
                            rejected=rejected.copy(), quality=quality)
            steps.append(dict(frame=frame, delay_ms=delay if frame is not None else 0,
                              session=foreign if reject == "session" else session,
                              corrupt_crc=reject == "crc", expected=expected))

        step()  # контроль до первой отправки
        return step

    for name, count, delay in (("normal", 11, 100), ("fast", 51, 20)):
        send = begin(name)
        for number in range(count):
            send(number, delay)
    for loss in (1, 5, 10, 30):
        send = begin(f"loss-{loss}")
        missing = set(rng.sample(range(1, 101), loss))
        pending = 0
        for number in range(102):
            if number in missing:
                pending += 1
            else:
                send(number, skip=pending)
                pending = 0

    send = begin("jitter")
    send(0)
    for number, delay in enumerate(rng.sample([40, 60, 80, 160, 220, 300], 6), 1):
        send(number, delay)
    send = begin("crc")
    send(0)
    send(1, reject="crc")
    send(2, skip=1)
    send = begin("duplicates")
    send(0)
    send(0, reject="duplicate")
    send(0, reject="duplicate")
    send(1)
    send = begin("reorder")
    send(0)
    send(2, skip=1)
    send(1, reject="old_or_ambiguous")
    send(3)
    send = begin("outage")
    send(0)
    send(1)
    send()  # дождаться lost до восстановления
    send(2, 100)
    send = begin("foreign")
    send(15)
    send(16, reject="session")
    send(16)
    send = begin("restart", 39)
    send(0)
    send(17, reject="session")
    send(1)
    send = begin("crc-stream")
    send(0)
    for number in range(1, 33):
        send(number, 15, reject="crc")
    send(33, skip=32)
    return plan


def check_timing(name, times_ms):
    delays = [b - a for a, b in zip(times_ms, times_ms[1:])]
    check(delays and min(delays) > 0, "отсутствуют интервалы отправки")
    rate = len(delays) * 1000 / sum(delays)
    spread = max(delays) - min(delays)
    if name == "fast":
        check(rate > 10, f"частота всего {rate:.2f} Гц")
    if name == "normal":
        check(9 <= rate <= 11, f"нештатная частота {rate:.2f} Гц")
    if name == "jitter":
        check(spread >= 150, f"разброс всего {spread:.1f} мс")
    return dict(hz=rate, min_delay_ms=min(delays), max_delay_ms=max(delays), spread_ms=spread)


def check_elapsed(previous_send, previous_age, status, observed, prefix):
    # Интервал и новый возраст округлены вниз. Их сумма не может
    # превысить всё время от отправки предыдущего принятого кадра.
    interval = status["quality"]["last_ms"]
    age = status["age_ms"]
    elapsed = (observed - previous_send) // MS
    check(type(interval) is int and type(age) is int and type(previous_age) is int
          and 0 <= previous_age <= interval and 0 <= age <= elapsed - interval,
          f"{prefix} прежний возраст {previous_age}, интервал {interval}, "
          f"новый возраст {age}, прошло не более {elapsed} мс")


def earliest_receipt(bound, observed, age, prefix):
    # Новая ревизия могла появиться во время предыдущего GET.
    # До его начала она ещё не была опубликована. Возраст округлён вниз.
    check(type(bound) is int and 0 <= bound <= observed, f"{prefix} неверное начало запроса")
    return bound - (age + 1) * MS + 1


def receipt_window(window, sample, admitted, prior, prefix):
    """Возможные моменты чтения последнего принятого пакета, в нс, включая границы."""
    sent, observed = sample["sent_ns"], sample["observed_ns"]
    status = sample["status"]
    age = status["age_ms"]
    check(type(age) is int and age >= 0, f"{prefix} неверный возраст")
    if window is not None:
        earliest, latest = window
        prior_age = prior["status"]["age_ms"]
        after = sent if sent is not None else prior["observed_ns"]
        ticks = sample.get("ticks", [])
        bounds = sample.get("tick_after_ns", [0] * len(ticks))
        check(len(bounds) == len(ticks), f"{prefix} неполные границы опроса")
        for (at, tick), bound in zip(ticks, bounds):
            check(type(tick) is int and prior_age < tick and type(at) is int
                  and after <= at <= observed and (prior_age >= 1500 or tick < 1500),
                  f"{prefix} неверный тик")
            earliest = max(earliest, earliest_receipt(bound, at, tick, prefix))
            latest = min(latest, at - tick * MS)
            after, prior_age = at, tick
        check(earliest <= latest, f"{prefix} противоречивые тики")
    if admitted:
        if window is None:
            earliest, latest = sent, observed
        else:
            interval = status["quality"]["last_ms"]
            floor = sample.get("prior_age_ms", prior_age)
            check(type(floor) is int and type(interval) is int and prior_age <= floor <= interval,
                  f"{prefix} интервал меньше наблюдавшегося возраста")
            # При округлении вниз d миллисекунд означает [d, d + 1).
            # Один поток публикует последний тик прежнего кадра до
            # чтения нового. При равных целых мс порядок остаётся важен.
            last_tick = bounds[-1] if bounds else 0
            earliest = max(sent, last_tick, earliest + interval * MS)
            latest += (interval + 1) * MS - 1
    else:
        check(window is not None and age >= prior_age, f"{prefix} возраст уменьшился")
        if sent is not None:
            # Отказ зарегистрирован не раньше отправки отклонённого пакета.
            earliest = max(earliest, sent - (age + 1) * MS + 1)
    bound = sample.get("after_request_ns", 0)
    earliest = max(earliest, earliest_receipt(bound, observed, age, prefix))
    latest = min(latest, observed - age * MS)
    check(earliest <= latest, f"{prefix} нет допустимого времени приёма")
    return earliest, latest


def verify(name, steps, samples):
    check(steps and len(samples) == len(steps), "неполный набор наблюдений")
    window = outage = None
    intervals = []
    times = []
    for index, (step, sample) in enumerate(zip(steps, samples)):
        expected, status = step["expected"], sample["status"]
        sent, observed = sample["sent_ns"], sample["observed_ns"]
        prefix = f"{name}[{index}]"
        check(type(observed) is int and observed >= 0 and
              (not index or observed >= samples[index - 1]["observed_ns"]),
              f"{prefix} нарушен порядок наблюдений")
        if step["frame"] is not None:
            check(type(sent) is int and samples[index - 1]["observed_ns"] <= sent <= observed,
                  f"{prefix} нарушен порядок отправок и наблюдений")
            times.append(sent / MS)
        else:
            check(sent is None, f"{prefix} лишняя отправка")
        check(type(status["revision"]) is int and status["revision"] >= 0,
              f"{prefix} неверная ревизия")
        if index:
            check(status["revision"] > samples[index - 1]["status"]["revision"],
                  f"{prefix} ревизия не сменилась")
        state = expected["connection"]
        readings = None if state != "live" else dict(
            speed_tenths_kmh=420, speed_limit_kmh=60, effort_percent=0, pressure_kpa=480,
            voltage_v=3100, distance_m=expected["frame"], doors_open=False)
        age = status["age_ms"]
        if state == "waiting":
            check(age is None, f"{prefix} неожиданный возраст")
        else:
            prior = samples[index - 1]["status"]
            admitted = expected["accepted_frames"] > prior["accepted_frames"]
            window = receipt_window(window, sample, admitted, samples[index - 1], prefix)
            check((age >= 1500) == (state == "lost"), f"{prefix} возраст не соответствует связи")
            if admitted and prior["accepted_frames"]:
                actual = status["quality"]["last_ms"]
                # На границе потеря и возврат могут попасть в один ответ live.
                check((actual >= 1500) == (prior["connection"] == "lost"),
                      f"{prefix} интервал {actual} мс не соответствует плану обрывов")
                intervals.append(actual)
                if prior["connection"] == "lost":
                    outage = actual - 1500
        last = intervals[-1] if intervals else None
        quality = dict(expected["quality"], min_ms=min(intervals, default=None),
                       max_ms=max(intervals, default=None), last_ms=last, recent_ms=intervals[-32:],
                       last_outage_ms=outage)
        wanted = dict(expected, quality=quality, readings=readings, discarded_after_pause=0,
                      discarded_after_error=0, source_errors=0, input_fault=False, unsaved_events=0,
                      sqlite="ready", alarms=dict(speed="inactive", doors="inactive"))
        for key, value in wanted.items():
            check(same_json(status[key], value),
                  f"{prefix} {key} получено {status[key]}, ожидалось {value}")
    return check_timing(name, times)


def read_snapshot(port):
    client = http.client.HTTPConnection(HOST, port, timeout=1)
    try:
        client.request("GET", "/api/v1/quality")
        reply = client.getresponse()
        check(reply.status == 200, f"HTTP {reply.status}")
        body = reply.read(65537)
        check(len(body) <= 65536, "ответ больше 64 КиБ")
        data = json.loads(body)
        check(isinstance(data, dict) and STATUS_KEYS <= data.keys() and type(data["revision"]) is int
              and isinstance(data["quality"], dict) and QUALITY_KEYS <= data["quality"].keys()
              and isinstance(data["rejected"], dict) and set(REASONS) <= data["rejected"].keys(),
              "неполный снимок диагностики")
        return data
    finally:
        client.close()


def free_port(kind):
    with socket.socket(socket.AF_INET, kind) as sock:
        sock.bind((HOST, 0))
        return sock.getsockname()[1]


def exercise(binary, steps, case, limit):
    udp, port = free_port(socket.SOCK_DGRAM), free_port(socket.SOCK_STREAM)
    case.update(udp=udp, http=port)
    env = dict(os.environ, QT_QPA_PLATFORM="offscreen", QT_QUICK_BACKEND="software",
               PEREGON_TRACE_BIND="1")
    if os.name == "nt":
        env.setdefault("QT_QPA_FONTDIR", str(Path(env["SYSTEMROOT"]) / "Fonts"))
    with tempfile.TemporaryDirectory() as work, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as out:
        trace = Path(work) / "panel.log"
        args = [binary, "--session", str(steps[0]["session"]), "--udp-port", str(udp),
                "--http-port", str(port), "--database", str(Path(work) / "events.sqlite")]
        ready = f"PG-READY udp={udp} http={port}".encode()
        with trace.open("wb") as log, subprocess.Popen(args, env=env, stderr=log) as panel:
            try:
                deadline = min(time.monotonic() + 8, limit)
                while ready not in trace.read_bytes().splitlines():
                    check(panel.poll() is None and time.monotonic() < deadline,
                          "панель не открыла оба порта")
                    time.sleep(0.025)
                for step in steps:
                    check(time.monotonic() < limit, "исчерпано время прогона")
                    observe(step, case["samples"], panel, out, udp, port)
                check(panel.poll() is None, "панель завершилась преждевременно")
            finally:
                if panel.poll() is None:
                    panel.kill()
                panel.wait(timeout=5)
                if ready not in trace.read_bytes().splitlines():
                    case["panel_log"] = trace.read_bytes()[-2000:].decode(errors="replace")


def accepted_send(samples, count):
    return next(s["sent_ns"] for s in samples if s["status"]["accepted_frames"] == count)


def is_retry(previous, data, samples, now, prefix):
    # До обработки UDP или наступления таймаута допустим лишь прежний снимок
    # с возможным обновлением возраста и ревизии по таймеру.
    age, revision = data["age_ms"], data["revision"]
    if not same_json(data, dict(previous, age_ms=age, revision=revision)):
        return False
    check(revision >= previous["revision"], f"{prefix} ревизия уменьшилась")
    if revision == previous["revision"]:
        check(same_json(age, previous["age_ms"]), f"{prefix} неожиданное изменение возраста")
        return True
    check(previous["age_ms"] is not None, f"{prefix} новая ревизия без изменения данных")
    # Отказы и обрыв не сдвигают начало отсчёта от последнего принятого кадра.
    upper = (now - accepted_send(samples, data["accepted_frames"])) // MS
    if data["connection"] == "live":
        upper = min(1499, upper)
    check(type(age) is int and previous["age_ms"] < age <= upper,
          f"{prefix} недопустимый возраст {age} мс при повторном опросе")
    return True


def observe(step, samples, panel, out, udp, port):
    frame = step["frame"]
    expected = step["expected"]
    previous = samples[-1]["status"] if samples else None
    prefix = f"шаг {len(samples)}"
    sent = None
    if frame is not None:
        packet = pack_frame(frame, step["session"], Telemetry(420, 60, 0, 480, 3100, frame))
        if step["corrupt_crc"]:
            packet = packet[:-1] + bytes([packet[-1] ^ 1])
        prior = samples[-1]
        target = (prior["sent_ns"] or prior["observed_ns"]) + step["delay_ms"] * MS
        time.sleep(max(0, target - time.perf_counter_ns()) / 1e9)
        sent = time.perf_counter_ns()
        check(out.sendto(packet, (HOST, udp)) == len(packet), "неполная отправка UDP")
    previous_request = samples[-1].get("request_ns", 0) if samples else 0
    sample = dict(sent_ns=sent)
    samples.append(sample)
    deadline = time.perf_counter_ns() + (3000 if expected["connection"] == "lost" else 1000) * MS
    while True:
        check(panel.poll() is None, "панель завершилась")
        request = time.perf_counter_ns()
        data = read_snapshot(port)
        now = time.perf_counter_ns()
        sample.update(status=data, observed_ns=now, request_ns=request,
                      after_request_ns=previous_request)
        check(now <= deadline, f"{prefix} нет подтверждения за отведённое время")
        if previous is None or not is_retry(previous, data, samples, now, prefix):
            break
        if data["age_ms"] != previous["age_ms"]:
            sample.setdefault("ticks", []).append([now, data["age_ms"]])
            sample.setdefault("tick_after_ns", []).append(previous_request)
        previous_request = request
        previous = data
        time.sleep(0.005 if frame is not None else 0.025)
    for key in ("session", "frame", "connection", "accepted_frames", "rejected"):
        check(same_json(data[key], expected[key]),
              f"{prefix} {key} получено {data[key]}, ожидалось {expected[key]}")
    if previous is not None:
        check(data["revision"] > previous["revision"], f"{prefix} ревизия не сменилась")
        if data["accepted_frames"] == previous["accepted_frames"]:
            check(type(data["age_ms"]) is int and data["age_ms"] >= previous["age_ms"],
                  f"{prefix} недопустимый возраст {data['age_ms']} мс")
        elif previous["accepted_frames"]:
            sample["prior_age_ms"] = previous["age_ms"]
            start = accepted_send(samples, previous["accepted_frames"])
            check_elapsed(start, sample["prior_age_ms"], data, now, prefix)


def save_json(path, value):
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as stream:
        temp = Path(stream.name)
    try:
        temp.write_text(json.dumps(value, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        temp.replace(path)
    finally:
        temp.unlink(missing_ok=True)


def save_csv(path, rows):
    with path.open("w", encoding="utf-8", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=rows[0])
        writer.writeheader()
        writer.writerows(rows)


def export(port, directory):
    data = read_snapshot(port)
    row = {}
    for key, value in data.items():
        if isinstance(value, dict):
            row.update({f"{key}.{k}": json.dumps(v) for k, v in value.items()})
        else:
            row[key] = json.dumps(value)
    save_csv(directory / "quality.csv", [row])
    save_json(directory / "quality.json", data)


def summary(case):
    fields = ("name", "passed", "error", "hz", "min_delay_ms", "max_delay_ms", "spread_ms")
    row = {key: case.get(key) for key in fields}
    samples = case["samples"]
    status = samples[-1].get("status", {}) if samples else {}
    row.update(frame=status.get("frame"), accepted=status.get("accepted_frames"),
               gaps=status.get("quality", {}).get("gaps"), rejected=json.dumps(status.get("rejected")))
    return row


def run(binary, seed, directory):
    limit = time.monotonic() + 70
    plan = make_plan(seed)
    cases = [dict(name=name, passed=False, error="опыт не завершён", samples=[]) for name in plan]
    report = dict(seed=seed, passed=False, cases=cases)
    save_json(directory / "results.json", report)
    save_csv(directory / "results.csv", [summary(case) for case in cases])
    save_json(directory / "plan.json", dict(seed=seed, profiles=plan))
    for case in cases:
        name = case["name"]
        steps = plan[name]
        try:
            check(time.monotonic() < limit, "исчерпано время прогона")
            exercise(binary, steps, case, limit)
            case.update(verify(name, steps, case["samples"]))
            case.update(passed=True, error="")
        except (ValueError, TypeError, KeyError, OSError, http.client.HTTPException,
                subprocess.SubprocessError) as exc:
            case["error"] = f"{type(exc).__name__} {exc}"
        print(name, "OK" if case["passed"] else case["error"], flush=True)
        save_csv(directory / "results.csv", [summary(c) for c in cases])
        save_json(directory / "results.json", report)
    report["passed"] = bool(cases) and all(case["passed"] for case in cases)
    save_json(directory / "results.json", report)
    return report["passed"]


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--panel", type=Path)
    mode.add_argument("--export-port", type=int)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--seed", type=int, default=38)
    args = parser.parse_args(argv)
    try:
        args.output.mkdir(parents=True, exist_ok=True)
        if args.export_port is not None:
            check(1 <= args.export_port <= 65535, "порт вне диапазона")
            export(args.export_port, args.output)
            return 0
        return 0 if run(args.panel.resolve(), args.seed, args.output) else 1
    except (OSError, ValueError, http.client.HTTPException) as exc:
        print(exc, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
