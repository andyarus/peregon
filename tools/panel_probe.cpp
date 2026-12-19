#include "display_samples.hpp"
#include "panel_run.hpp"
#include "status_json.hpp"

#include <QDeadlineTimer>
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

void checkHttp(const Trace &trace, const std::vector<Reply> &replies, Mode mode)
{
    require(replies.size() == 1200, "Missing status request");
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
        const QJsonObject alarms{{"speed", n >= 301 ? "active" : "inactive"},
                                 {"doors", expected.doors_open ? "active" : "inactive"}};
        require(state.frame == unsigned(n) && state.age >= 0 && state.age < 1500
                && state.accepted == counts[n] && json.value("accepted_frames").toInteger(-1) == counts[n]
                && json.value("age_ms").toInteger(-1) == state.age && json.value("alarms") == alarms
                && json.value("rejected") == noErrors && json.value("source_errors").toInt(-1) == 0
                && json.value("discarded_after_pause").toInt(-1) == 0
                && json.value("discarded_after_error").toInt(-1) == 0
                && json.value("input_fault").isBool() && !json.value("input_fault").toBool()
                && json.value("revision").toInteger(-1) == qint64(publications - 1)
                && json.value("session").toInt() == 1
                && json.value("connection") == QStringLiteral("live")
                && json.value("unsaved_events").toInt(-1) == 0
                && json.value("sqlite") == QStringLiteral("ready")
                && readings.value("speed_tenths_kmh").toInt() == expected.speed_tenths_kmh
                && readings.value("speed_limit_kmh").toInt() == expected.speed_limit_kmh
                && readings.value("pressure_kpa").toInt() == expected.pressure_kpa
                && readings.value("distance_m").toInt() == expected.distance_m
                && readings.value("voltage_v").toInt() == expected.voltage_v
                && readings.value("effort_percent").toInt(-101) == expected.effort_percent
                && readings.value("doors_open").isBool()
                && readings.value("doors_open").toBool() == expected.doors_open,
                "Invalid HTTP revision or readings");
        if (reply.started >= trace.blocked && reply.finished < trace.released)
            ++overlaps;
    }
    while (accesses < trace.access.size()) {
        require(trace.access[accesses++].second, "Unexpected extra HTTP read");
        ++publications;
    }
    require(publications == trace.published.size(), "Different HTTP and panel publication count");
    require(overlaps > 0, "No complete HTTP exchange during the transaction");
}

void checkDisk(const QString &file, const Trace &trace, Mode mode)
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
        const auto &saved = rows[index];
        const auto f = expectedFrame(n, mode);
        const auto *facts = std::get_if<peregon::FrameFacts>(&saved.facts);
        require(saved.run_id == peregon::RunId{1} && facts
                && facts->speed_tenths_kmh == f.speed_tenths_kmh
                && facts->speed_limit_kmh == f.speed_limit_kmh
                && facts->doors_open == f.doors_open, "Wrong run or persisted event facts");
        if (index == 1 && mode != Mode::baseline)
            require(n == 301 && type == peregon::EventType::speed_on,
                    "Delayed event was not the expected speed alarm");
        ++index;
    };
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
    trace.access.reserve(12000);
    if (mode != Mode::baseline) {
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
    run.onAccepted([&](unsigned n, Time at) {
        if (n == 0 || n > 700 || trace.accepted[n] != Time{})
            trace.repeated = true;
        else
            trace.accepted[n] = at;
    });
    Time measureFrom = Time::max();
    run.window().transferred = [&](Time at, const QImage &pixels) {
        if (mode == Mode::dynamic && at >= measureFrom && at <= measureFrom + 60s
            && !samples.cardMatches(pixels))
            trace.missingCard = true;
        trace.shown.emplace_back(at, samples.recognize(pixels));
    };
    run.window().resize(size);
    run.start();
    QDeadlineTimer deadline(10000);
    while (!run.window().transfers() && !deadline.hasExpired())
        QTest::qWait(5);
    require(run.window().transfers() && run.port() && (mode == Mode::baseline || run.httpPort()),
            "No output or bound port");
    const auto begin = Clock::now() + 10500ms;
    measureFrom = begin;
    auto sender = std::async(std::launch::async, transmit, run.port(), begin, mode);
    std::future<std::vector<Reply>> client;
    if (mode != Mode::baseline)
        client = std::async(std::launch::async, pollStatus, run.httpPort(), begin);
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
    run.window().transferred = {};
    run.window().close();
    QDeadlineTimer closing(10000);
    while (run.window().isVisible() && !closing.hasExpired())
        QTest::qWait(5);
    require(!run.window().isVisible(), "Unfinished shutdown or unsaved records");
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

} // namespace

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    app.setQuitOnLastWindowClosed(false);
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    try {
        const auto mode = app.arguments().value(1);
        if (mode == "calibrate") {
            for (auto size : {QSize(1280, 720), QSize(1024, 768)})
                DisplaySamples calibration(Mode::dynamic, size, 302);
        } else if (mode == "baseline")
            runMinute(Mode::baseline);
        else if (mode == "load")
            runMinute(Mode::load);
        else if (mode == "dynamic")
            runMinute(Mode::dynamic);
        else if (mode == "dynamic-small")
            runMinute(Mode::dynamic, {1024, 768});
        else
            throw std::runtime_error("Use calibrate, baseline, load, dynamic or dynamic-small");
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
