#include "display_samples.hpp"
#include "panel_run.hpp"
#include "status_json.hpp"

#include <QDeadlineTimer>
#include <QFont>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQuickItem>
#include <QSGRendererInterface>
#include <QTemporaryDir>
#include <QTest>

#include <algorithm>
#include <array>
#include <cstdio>
#include <future>
#include <stdexcept>
#include <thread>

namespace {
using namespace measure;
using namespace std::chrono_literals;

void require(bool ok, const char *message)
{
    if (!ok)
        throw std::runtime_error(message);
}

struct Trace {
    std::array<Time, 701> accepted{};
    std::vector<std::pair<Time, int>> shown;
    std::vector<std::pair<Time, bool>> access;
    struct Publication {
        QByteArray json;
        unsigned frame;
        qint64 age;
        qint64 accepted;
    };
    std::vector<Publication> published;
    bool publicationError{};
    bool missingCard{};
    Time blocked{}, released{};
    Time controlConfirmed{};
    int inserts{};
    int commits{};
    bool repeated{};
};

bool same(const pg_frame &a, const pg_frame &b)
{
    return a.session == b.session && a.frame_number == b.frame_number
        && a.speed_tenths_kmh == b.speed_tenths_kmh && a.speed_limit_kmh == b.speed_limit_kmh
        && a.pressure_kpa == b.pressure_kpa && a.voltage_v == b.voltage_v
        && a.effort_percent == b.effort_percent && a.distance_m == b.distance_m
        && a.doors_open == b.doors_open;
}

long long micros(Time now, Time origin)
{
    return std::chrono::duration_cast<std::chrono::microseconds>(now - origin).count();
}

struct Transitions {
    Time lost{}, restored{};
};

Transitions checkHttp(const Trace &trace, const std::vector<Reply> &replies, Mode mode)
{
    const bool outage = mode == Mode::outage;
    require(replies.size() == (outage ? 120 : 1200), "Missing status request");
    Transitions http;
    int previous = 0;
    int overlaps = 0;
    require(!trace.publicationError && !trace.published.empty(), "Broken panel revision sequence");
    std::size_t accesses = 0, publications = 0;
    std::array<int, 701> counts{};
    for (int n = 1; n <= 700; ++n)
        counts[n] = counts[n - 1] + (trace.accepted[n] != Time{});
    const QJsonObject noErrors{{"length", 0}, {"signature", 0}, {"version", 0}, {"flags", 0},
        {"crc", 0}, {"range", 0}, {"session", 0}, {"duplicate", 0}, {"old_or_ambiguous", 0}};
    for (const auto &reply : replies) {
        while (accesses < trace.access.size() && trace.access[accesses].second) {
            ++publications;
            ++accesses;
        }
        require(accesses < trace.access.size() && publications && publications <= trace.published.size(),
                "Missing HTTP selection");
        const auto selected = trace.access[accesses++].first;
        require(reply.started <= selected && selected <= reply.finished
                && reply.body == trace.published[publications - 1].json,
                "Response does not match the panel at snapshot selection");
        const auto json = QJsonDocument::fromJson(reply.body).object();
        const int n = json.value("frame").toInt();
        require(n > 0 && n <= 700 && trace.accepted[n] != Time{} && trace.accepted[n] <= reply.finished,
                "HTTP frame was never accepted");
        const auto expected = expectedFrame(n, mode);
        const auto readings = json.value("readings").toObject();
        const auto &state = trace.published[publications - 1];
        const bool lost = json.value("connection") == QStringLiteral("lost");
        const bool speeding = expected.speed_tenths_kmh > 10 * expected.speed_limit_kmh;
        const QJsonObject alarms{{"speed", speeding ? "active" : "inactive"},
                                 {"doors", expected.doors_open ? "active" : "inactive"}};
        require(n >= previous && state.frame == unsigned(n) && state.age >= 0
                && state.accepted == counts[n] && json.value("accepted_frames").toInteger(-1) == counts[n]
                && json.value("age_ms").toInteger(-1) == state.age && json.value("alarms") == alarms
                && json.value("rejected") == noErrors && json.value("source_errors").toInt(-1) == 0
                && json.value("discarded_after_pause").toInt(-1) == 0
                && json.value("discarded_after_error").toInt(-1) == 0
                && json.value("input_fault").isBool() && !json.value("input_fault").toBool()
                && json.value("revision").toInteger(-1) == qint64(publications - 1)
                && json.value("session").toInt() == 1
                && json.value("unsaved_events").toInt(-1) == 0
                && json.value("sqlite") == QStringLiteral("ready"), "Invalid HTTP status metadata");
        previous = n;
        if (lost) {
            require(outage && n == 4 && state.age >= 1500 && json.value("readings").isNull()
                    && selected >= trace.accepted[n] + 1500ms, "Invalid HTTP loss");
            if (http.lost == Time{})
                http.lost = reply.finished;
        } else {
            require(json.value("connection") == QStringLiteral("live") && state.age < 1500
                && readings.value("speed_tenths_kmh").toInt() == expected.speed_tenths_kmh
                && readings.value("speed_limit_kmh").toInt() == expected.speed_limit_kmh
                && readings.value("pressure_kpa").toInt() == expected.pressure_kpa
                && readings.value("distance_m").toInt() == expected.distance_m
                && readings.value("voltage_v").toInt() == expected.voltage_v
                && readings.value("effort_percent").toInt(-101) == expected.effort_percent
                && readings.value("doors_open").isBool()
                && readings.value("doors_open").toBool() == expected.doors_open,
                "Invalid HTTP revision or readings");
            if (outage && http.lost != Time{}) {
                require(n > 4, "HTTP returned to old readings");
                if (http.restored == Time{})
                    http.restored = reply.finished;
            }
        }
        if (reply.started >= trace.blocked && reply.finished < trace.released)
            ++overlaps;
    }
    while (accesses < trace.access.size()) {
        require(trace.access[accesses++].second, "Unexpected extra HTTP read");
        ++publications;
    }
    require(publications == trace.published.size(), "Different HTTP and panel publication count");
    require(overlaps > 0, "No complete HTTP exchange during the transaction");
    if (outage)
        require(replies.front().started < trace.blocked && replies.back().started >= trace.released
                && http.lost != Time{} && http.lost < trace.accepted[5]
                && trace.accepted[5] <= http.restored && http.restored < trace.released,
                "HTTP did not cover loss and recovery during the delay");
    return http;
}

std::vector<peregon::Event> checkDisk(const QString &file, const Trace &trace,
                                     Mode mode, peregon::RunId run = {1})
{
    peregon::HistoryStore store;
    require(store.open(file).isEmpty(), "Cannot reopen test database");
    std::vector<peregon::Event> rows;
    std::optional<std::int64_t> before;
    do {
        const auto page = store.read({1, 1, before});
        require(page.error.empty(), "Cannot read events");
        for (const auto &row : page.rows)
            rows.push_back(row.event);
        if (page.rows.size() < peregon::history_page_size)
            break;
        before = page.rows.back().id;
    } while (rows.size() <= 10000);
    std::reverse(rows.begin(), rows.end());
    std::size_t index = 0;
    const auto event = [&](unsigned n, peregon::EventType type) {
        require(index < rows.size() && rows[index].frame_number == n && rows[index].type == type
                && rows[index].sequence == index + 1 && rows[index].session == 1, "Wrong event order");
        const auto &saved = rows[index++];
        require(saved.run_id == run, "Wrong event run");
        if (type == peregon::EventType::lost) {
            const auto *loss = std::get_if<peregon::LossFacts>(&saved.facts);
            require(loss && loss->threshold == 1500ms && loss->age >= 1500ms && loss->age <= 1600ms,
                    "Invalid timeout on disk");
            return;
        }
        const auto f = expectedFrame(n, mode);
        const auto *facts = std::get_if<peregon::FrameFacts>(&saved.facts);
        require(facts && facts->speed_tenths_kmh == f.speed_tenths_kmh
                && facts->speed_limit_kmh == f.speed_limit_kmh
                && facts->doors_open == f.doors_open, "Wrong run or persisted event facts");
        if (index == 2 && mode != Mode::baseline && mode != Mode::outage)
            require(n == 301 && type == peregon::EventType::speed_on,
                    "Delayed event was not the expected speed alarm");
    };
    if (mode == Mode::outage) {
        using enum peregon::EventType;
        event(1, connected);
        event(2, speed_on);
        event(3, speed_off);
        event(4, lost);
        event(5, restored);
        require(rows.size() == 5 && trace.inserts == 5 && trace.commits == 5,
                "Missing, repeated or uncommitted outage event");
        return rows;
    }
    bool doors = false, speed = false;
    for (unsigned n = 1; n <= 700; ++n) {
        if (trace.accepted[n] == Time{})
            continue;
        const auto f = expectedFrame(n, mode);
        if (!index)
            event(n, peregon::EventType::connected);
        if (doors != f.doors_open) {
            doors = f.doors_open;
            event(n, doors ? peregon::EventType::doors_on : peregon::EventType::doors_off);
        }
        if (!speed && f.speed_limit_kmh == 60) {
            speed = true;
            event(n, peregon::EventType::speed_on);
        }
    }
    require(rows.size() == index && trace.inserts == trace.commits && int(index) == trace.commits,
            "Missing, extra or uncommitted events");
    return rows;
}

void checkSeries(const Trace &trace, const std::vector<Sent> &sent, Mode mode)
{
    require(sent.size() == 700 && !trace.repeated, "Missing send or repeated acceptance");
    const auto cutoff = sent.back().started + 100ms;
    std::array<Time, 701> first{};
    int latest = 0;
    for (const auto &[at, n] : trace.shown) {
        if (at > cutoff)
            break;
        require(n >= latest && n <= 700, "Unknown, mixed or out-of-order image");
        if (n) {
            require(trace.accepted[n] != Time{} && trace.accepted[n] <= at, "Display before receipt");
            require(at - trace.accepted[n] < 1500ms, "Expired display");
            if (first[n] == Time{})
                first[n] = at;
        }
        latest = n;
    }
    int received = 0, timely = 0, held = 0, heldReceived = 0, heldTimely = 0, pairs = 0;
    bool previousInside = false;
    for (unsigned n = 1; n <= 700; ++n) {
        const auto &entry = sent[n - 1];
        require(same(entry.fields, expectedFrame(n, mode)), "Wrong transmitted profile");
        if (n <= 100)
            continue;
        const auto start = entry.started;
        const auto arrival = trace.accepted[n];
        const bool accepted = arrival != Time{} && arrival <= cutoff;
        require(!accepted || arrival >= start, "Clock mismatch");
        const bool onTime = accepted && first[n] != Time{} && first[n] - start <= 100ms;
        received += accepted;
        timely += onTime;
        const bool inside = trace.blocked <= start && start < trace.released;
        held += inside;
        heldReceived += inside && accepted;
        heldTimely += inside && onTime;
        const bool shownInside = inside && onTime && first[n] < trace.released;
        pairs += previousInside && shownInside;
        previousInside = shownInside;
        std::printf("frame,%u,%lld,%lld,%lld\n", n, micros(start, sent[100].started),
                    accepted ? micros(arrival, start) : -1, first[n] == Time{} ? -1 : micros(first[n], arrival));
    }
    std::printf("received=%d timely=%d held=%d received_held=%d timely_held=%d pairs=%d\n",
                received, timely, held, heldReceived, heldTimely, pairs);
    require(received >= 594 && timely >= 570, "Minute thresholds not reached");
    if (mode != Mode::baseline) {
        require(trace.accepted[301] != Time{} && trace.accepted[301] <= trace.blocked
                && trace.released - trace.blocked >= 5s && trace.released < cutoff,
                "Missing five-second delay at speed alarm");
        require(held >= 49 && 100 * heldReceived >= 99 * held && 100 * heldTimely >= 95 * held,
                "Transaction thresholds not reached");
        if (mode == Mode::dynamic)
            require(pairs >= 40, "Not enough neighboring full images during delay");
    }
}

void observe(PanelRun &run, Trace &trace, bool http, std::promise<Time> *control = nullptr)
{
    trace.access.reserve(12000);
    if (http) {
        run.onAccess([&](bool publish) { trace.access.emplace_back(Clock::now(), publish); });
        run.window().presentedState = [&](const auto &state, const auto &input, const auto &source) {
            if (source.storage.closing)
                return;
            const auto json = statusJson(state, input, source);
            if (source.revision == trace.published.size())
                trace.published.push_back({json, state.frame_number.value_or(0),
                    state.age ? qint64(state.age->count()) : -1, qint64(state.accepted_frames)});
            else if (source.revision + 1 != trace.published.size() || trace.published.back().json != json)
                trace.publicationError = true;
        };
    }
    run.onAccepted([&, control](unsigned n, Time at) {
        if (n == 0 || n > 700 || trace.accepted[n] != Time{})
            trace.repeated = true;
        else {
            trace.accepted[n] = at;
            if (control && n == 4) {
                trace.controlConfirmed = Clock::now();
                control->set_value(trace.controlConfirmed);
            }
        }
    });
}

void startPanel(PanelRun &run, QSize size, bool http)
{
    run.window().resize(size);
    run.start();
    QDeadlineTimer deadline(10000);
    while (!run.window().transfers() && !deadline.hasExpired())
        QTest::qWait(5);
    require(run.window().transfers() && run.port() && (!http || run.httpPort()),
            "No output or bound port");
}

void stopPanel(PanelRun &run)
{
    run.window().transferred = {};
    run.window().close();
    QDeadlineTimer closing(10000);
    while (run.window().isVisible() && !closing.hasExpired())
        QTest::qWait(5);
    require(!run.window().isVisible(), "Unfinished shutdown or unsaved records");
}

void runMinute(Mode mode, QSize size = {1280, 720})
{
    DisplaySamples samples(mode, size);
    QTemporaryDir dir;
    require(dir.isValid(), "Cannot create isolated directory");
    const auto file = dir.filePath(QStringLiteral("bench.sqlite"));
    Trace trace;
    PanelRun run(1, {1}, file, 0, [&](peregon::WriteStep step) {
        if (step == peregon::WriteStep::inserted && ++trace.inserts == 2 && mode != Mode::baseline) {
            trace.blocked = Clock::now();
            std::this_thread::sleep_for(5s);
            trace.released = Clock::now();
        }
        if (step == peregon::WriteStep::committed)
            ++trace.commits;
        return true;
    }, Clock::now, mode != Mode::baseline ? std::optional<quint16>{0} : std::nullopt);
    observe(run, trace, mode != Mode::baseline);
    Time measureFrom = Time::max();
    run.window().transferred = [&](Time at, const QImage &pixels) {
        if (mode == Mode::dynamic && at >= measureFrom && at <= measureFrom + 60s
            && !samples.cardMatches(pixels))
            trace.missingCard = true;
        trace.shown.emplace_back(at, samples.recognize(pixels));
    };
    startPanel(run, size, mode != Mode::baseline);
    const auto begin = Clock::now() + 10500ms;
    measureFrom = begin;
    auto sender = std::async(std::launch::async, transmit, run.port(), begin, mode);
    std::future<std::vector<Reply>> client;
    if (mode != Mode::baseline)
        client = std::async(std::launch::async, pollStatus, run.httpPort(), begin, 1200);
    bool selected = false;
    while (Clock::now() < begin + 60100ms) {
        QTest::qWait(2);
        if (mode == Mode::dynamic && !selected && trace.accepted[10] != Time{}) {
            auto *root = run.window().scene().rootObject();
            auto *overview = root->findChild<QQuickItem *>(QStringLiteral("overviewGesture"));
            require(overview, "No overview");
            QTest::mouseClick(&run.window(), Qt::LeftButton, Qt::NoModifier,
                              overview->mapToScene({30, 20}).toPoint());
            selected = true;
        }
        if (mode == Mode::dynamic && Clock::now() >= begin) {
            auto *label = run.window().scene().rootObject()->findChild<QQuickItem *>(QStringLiteral("cardTitle"));
            require(label && label->isVisible() && label->property("text") == QStringLiteral("Подключение"),
                    "Missing warm-up card");
        }
    }
    stopPanel(run);
    require(!trace.missingCard, "Connection card not shown during dynamic series");
    const auto sent = sender.get();
    checkSeries(trace, sent, mode);
    if (client.valid())
        checkHttp(trace, client.get(), mode);
    checkDisk(file, trace, mode);
    if (mode != Mode::baseline)
        std::printf("sqlite,run=01000000-0000-0000-0000-000000000000,sequence=2,frame=301,"
                    "begin_us=%lld,end_us=%lld,committed=1\n",
                    micros(trace.blocked, sent[100].started), micros(trace.released, sent[100].started));
}

struct Outage {
    struct Record {
        Time at;
        peregon::Event event;
    };
    std::vector<Record> queued, confirmed;
    Time thirdCommit{};
    std::promise<Time> alarmSaved, inserted, control;
};

std::vector<Sent> sendOutage(quint16 port, Time begin, Outage &trial)
{
    const auto wait = [](std::promise<Time> &signal) {
        auto timestamp = signal.get_future();
        require(timestamp.wait_for(2s) == std::future_status::ready, "Missing outage milestone");
        return timestamp.get();
    };
    Time resume;
    return transmitOutage(port, [&](unsigned n) -> Time {
        if (n == 1)
            return begin - 100ms;
        if (n == 2)
            return begin + 100ms;
        if (n == 3)
            return wait(trial.alarmSaved) + 100ms;
        if (n == 4)
            return wait(trial.inserted) + 100ms;
        if (n == 5)
            resume = wait(trial.control) + 3s;
        return resume + (n - 5) * 100ms;
    });
}

Transitions checkOutageImages(const Trace &trace)
{
    Transitions screen;
    int latest = 0;
    for (const auto &[at, n] : trace.shown) {
        if (n == lostImage) {
            require(latest == 4 && at >= trace.accepted[4] + 1500ms, "Unexpected loss image");
            if (screen.lost == Time{})
                screen.lost = at;
            continue;
        }
        if (n < latest || n > int(outageFrames)) {
            std::fprintf(stderr, "outage image=%d previous=%d elapsed_us=%lld\n",
                         n, latest, micros(at, trace.shown.front().first));
            throw std::runtime_error("Mixed, unknown or reversed outage image");
        }
        if (!n)
            continue;
        require(trace.accepted[n] != Time{} && trace.accepted[n] <= at
                && at - trace.accepted[n] < 1500ms, "Stale or unreceived frame on screen");
        if (n > 4) {
            require(screen.lost != Time{}, "Recovered without visible loss");
            if (screen.restored == Time{})
                screen.restored = at;
        }
        latest = n;
    }
    require(screen.lost != Time{} && screen.lost - trace.accepted[4] <= 1600ms
            && screen.restored >= trace.accepted[5], "Missing or late outage transition");
    return screen;
}

bool sameFacts(const peregon::Event &observation, const peregon::Event &disk)
{
    using namespace peregon;
    if (std::chrono::floor<std::chrono::milliseconds>(observation.utc) != disk.utc)
        return false;
    if (const auto *loss = std::get_if<LossFacts>(&disk.facts)) {
        const auto *other = std::get_if<LossFacts>(&observation.facts);
        return other && other->age == loss->age && other->threshold == loss->threshold;
    }
    const auto &frame = std::get<FrameFacts>(disk.facts);
    const auto *other = std::get_if<FrameFacts>(&observation.facts);
    return other && other->speed_tenths_kmh == frame.speed_tenths_kmh
           && other->speed_limit_kmh == frame.speed_limit_kmh && other->doors_open == frame.doors_open;
}

void checkOutageWrites(const Outage &trial, peregon::RunId id, const Trace &trace,
                       const std::vector<peregon::Event> &disk,
                       const std::vector<Sent> &sent, Transitions screen, bool load)
{
    using enum peregon::EventType;
    constexpr std::array types{connected, speed_on, speed_off, lost, restored};
    const auto &queued = trial.queued;
    const auto &saved = trial.confirmed;
    require(queued.size() == types.size() && saved.size() == types.size() && disk.size() == types.size(),
            "Missing queued, confirmed or persisted event");
    for (unsigned i = 0; i < types.size(); ++i) {
        for (const auto *event : {&queued[i].event, &saved[i].event})
            require(event->run_id == id && event->session == 1 && event->sequence == i + 1
                    && event->frame_number == i + 1 && event->type == types[i], "Incorrect write identity");
        require(sameFacts(queued[i].event, disk[i]) && sameFacts(saved[i].event, disk[i]),
                "Event facts or UTC changed during persistence");
        require(queued[i].at <= saved[i].at, "Write reply before enqueue");
    }
    require(saved[1].at < sent[2].started && trace.accepted[3] <= trace.blocked
            && trace.blocked <= sent[3].started && trace.accepted[4] <= trace.controlConfirmed
            && trace.controlConfirmed - trace.blocked <= 500ms, "Control missed the insertion window");
    require(queued[3].at >= trace.accepted[4] + 1500ms && queued[3].at <= screen.lost
            && queued[4].at >= trace.accepted[5] && queued[4].at <= screen.restored,
            "Queue timestamps do not match the observed transitions");
    if (load)
        require(trace.released - trace.blocked >= 5s && screen.restored < trace.released
                && queued[3].at < queued[4].at && queued[4].at < trace.released
                && trace.released <= trial.thirdCommit && trial.thirdCommit <= saved[2].at,
                "Outage did not overlap the delayed write");
}

Clock::duration runOutage(const DisplaySamples &samples, unsigned number, bool load)
{
    QTemporaryDir dir;
    require(dir.isValid(), "Cannot create outage database directory");
    const auto file = dir.filePath(QStringLiteral("outage.sqlite"));
    const peregon::RunId id{static_cast<std::uint8_t>(number)};
    Trace trace;
    Outage trial;
    PanelRun run(1, id, file, 0, [&](peregon::WriteStep step) {
        if (step == peregon::WriteStep::inserted && ++trace.inserts == 3) {
            trace.blocked = Clock::now();
            trial.inserted.set_value(trace.blocked);
            if (load)
                std::this_thread::sleep_until(trace.blocked + 5s);
            trace.released = Clock::now();
        }
        if (step == peregon::WriteStep::committed && ++trace.commits == 3)
            trial.thirdCommit = Clock::now();
        return true;
    }, Clock::now, load ? std::optional<quint16>{0} : std::nullopt);
    observe(run, trace, load, &trial.control);
    run.onWrite([&](const peregon::Event &event, bool saved) {
        auto &records = saved ? trial.confirmed : trial.queued;
        records.push_back({Clock::now(), event});
        if (saved && records.size() == 2 && event.type == peregon::EventType::speed_on)
            trial.alarmSaved.set_value(records.back().at);
    });
    run.window().transferred = [&](Time at, const QImage &pixels) {
        trace.shown.emplace_back(at, samples.recognize(pixels));
    };
    startPanel(run, {1280, 720}, load);
    const auto begin = Clock::now() + 500ms;
    auto sender = std::async(std::launch::async, sendOutage, run.port(), begin, std::ref(trial));
    std::future<std::vector<Reply>> client;
    if (load)
        client = std::async(std::launch::async, pollStatus, run.httpPort(), begin, 120);
    while (Clock::now() < begin + 6s)
        QTest::qWait(2);
    stopPanel(run);
    const auto sent = sender.get();
    require(sent.size() == outageFrames && !trace.repeated
            && std::none_of(trace.accepted.begin() + outageFrames + 1, trace.accepted.end(),
                            [](Time at) { return at != Time{}; }),
            "Missing send or unexpected acceptance");
    for (unsigned n = 1; n <= outageFrames; ++n)
        require(same(sent[n - 1].fields, expectedFrame(n, Mode::outage))
                && ((n > 5 && trace.accepted[n] == Time{}) || trace.accepted[n] >= sent[n - 1].started),
                "Missing control, wrong profile or invalid receipt time");
    require(sent[4].started >= trace.controlConfirmed + 3s
            && sent[4].started < trace.controlConfirmed + 3100ms, "Incorrect UDP silence interval");
    const auto screen = checkOutageImages(trace);
    const auto http = load ? checkHttp(trace, client.get(), Mode::outage) : Transitions{};
    const auto disk = checkDisk(file, trace, Mode::outage, id);
    checkOutageWrites(trial, id, trace, disk, sent, screen, load);
    const auto stamp = [](Time at) { return at == Time{} ? -1LL : micros(at, Time{}); };
    std::printf("outage,%u,alarm_saved_us=%lld,accepted_us=%lld,control_us=%lld,resume_us=%lld,"
                "lost_us=%lld,restored_us=%lld,http_count=%d,"
                "delay_us=%lld,http_lost_us=%lld,http_restored_us=%lld,enqueued_loss_us=%lld,"
                "enqueued_restore_us=%lld,sequence=3,insert_us=%lld,release_us=%lld,commit_us=%lld,"
                "confirmed_us=%lld,rows=5\n",
                number, stamp(trial.confirmed[1].at), stamp(trace.accepted[4]), stamp(trace.controlConfirmed),
                stamp(sent[4].started), stamp(screen.lost), stamp(screen.restored), load ? 120 : 0,
                micros(screen.lost, trace.accepted[4]), stamp(http.lost),
                stamp(http.restored), stamp(trial.queued[3].at), stamp(trial.queued[4].at),
                stamp(trace.blocked), stamp(trace.released), stamp(trial.thirdCommit),
                stamp(trial.confirmed[2].at));
    return screen.lost - trace.accepted[4];
}

void runOutages(bool load)
{
    DisplaySamples samples(Mode::outage, {1280, 720}, outageFrames);
    Clock::duration worst{};
    for (unsigned trial = 1; trial <= 10; ++trial)
        worst = std::max(worst, runOutage(samples, trial, load));
    std::printf("outages=10 worst_us=%lld\n", micros(Time{} + worst, Time{}));
}

} // namespace

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
#ifdef Q_OS_WIN
    if (QGuiApplication::platformName() == QStringLiteral("offscreen"))
        QGuiApplication::setFont(QFont(QStringLiteral("Arial")));
#endif
    app.setQuitOnLastWindowClosed(false);
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    try {
        const auto mode = app.arguments().value(1);
        if (mode == "calibrate") {
            for (auto size : {QSize(1280, 720), QSize(1024, 768)})
                DisplaySamples calibration(Mode::dynamic, size, 302);
            DisplaySamples outages(Mode::outage, {1280, 720}, outageFrames);
        } else if (mode == "baseline")
            runMinute(Mode::baseline);
        else if (mode == "load")
            runMinute(Mode::load);
        else if (mode == "dynamic")
            runMinute(Mode::dynamic);
        else if (mode == "dynamic-small")
            runMinute(Mode::dynamic, {1024, 768});
        else if (mode == "outage-check") {
            DisplaySamples samples(Mode::outage, {1280, 720}, outageFrames);
            runOutage(samples, 1, true);
        } else if (mode == "outages" || mode == "outages-load")
            runOutages(mode == "outages-load");
        else
            throw std::runtime_error("Use calibrate, baseline, load, dynamic, dynamic-small, outage-check, outages or outages-load");
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
