#include "display_samples.hpp"
#include "panel_run.hpp"
#include "status_json.hpp"

#include <QDeadlineTimer>
#include <QFont>
#include <QGuiApplication>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJSValue>
#include <QQuickItem>
#include <QSemaphore>
#include <QSGRendererInterface>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>
#include <QUdpSocket>
#include <QWheelEvent>

#include <algorithm>
#include <array>
#include <cstdio>
#include <future>
#include <stdexcept>
#include <thread>

namespace {
using namespace measure;
using namespace std::chrono_literals;

constexpr auto outageDuration = 7s;
constexpr int outageRequests = int(outageDuration / 50ms);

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
    require(replies.size() == (outage ? outageRequests : 1200), "Missing status request");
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
    if (outage) {
        const auto stamp = [](Time at) { return at == Time{} ? -1LL : micros(at, Time{}); };
        std::printf("coverage,first_us=%lld,insert_us=%lld,lost_us=%lld,frame5_us=%lld,"
                    "restored_us=%lld,release_us=%lld,last_us=%lld\n",
                    stamp(replies.front().started), stamp(trace.blocked), stamp(http.lost),
                    stamp(trace.accepted[5]), stamp(http.restored), stamp(trace.released),
                    stamp(replies.back().started));
        require(replies.front().started < trace.blocked && replies.back().started >= trace.released,
                "HTTP requests did not span the delayed transaction");
        require(http.lost != Time{} && trace.blocked <= http.lost && http.lost < trace.accepted[5],
                "No HTTP loss between insertion and frame 5");
        require(trace.accepted[5] <= http.restored && http.restored < trace.released,
                "No HTTP recovery between frame 5 and release");
    }
    Clock::duration latest{};
    for (const auto &reply : replies)
        latest = std::max(latest, reply.writeOffset);
    std::printf("http,requests=%d,slot_us=50000,latest_write_us=%lld\n", int(replies.size()),
                micros(Time{latest}, Time{}));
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
        for (const auto &row : page.rows) {
            if (mode == Mode::history) {
                const auto expected = 121 - int(rows.size());
                require(row.id == expected && expected > 0, "Missing, extra or repeated SQLite id");
                if (expected < 120)
                    require(row.event.run_id == peregon::RunId{2} && row.event.sequence == unsigned(expected),
                            "Original history changed");
            }
            rows.push_back(row.event);
        }
        if (page.rows.size() < peregon::history_page_size)
            break;
        before = page.rows.back().id;
    } while (rows.size() <= 10000);
    if (mode == Mode::history) {
        require(rows.size() == 121, "History does not contain exactly 121 rows");
        rows.resize(2); // Check this run's connection and speed alarm below.
    }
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

// Dynamic T-16 can leave hundreds of real FULL transactions outstanding.
// Count only successful main-thread replies as progress, never input or redraws.
struct WriteProgress {
    int queued{}, saved{}, pending{};
    Time start{}, lastReply{};
    bool draining{}, stalled{};

    void begin(Time now)
    {
        pending = queued - saved;
        start = lastReply = now;
        draining = true;
    }
    bool expired(Time now) const
    {
        const auto progress = pending > 2 ? lastReply : start;
        return stalled || now - progress >= 10s || now - start >= 60s;
    }
    void observe(bool committed, Time now)
    {
        if (committed) {
            ++saved;
            if (draining) {
                // A late reply during event processing must not hide a stall.
                stalled = expired(now);
                lastReply = now;
            }
        } else {
            ++queued;
        }
    }
};

void stopPanel(PanelRun &run, WriteProgress *writes = nullptr)
{
    run.window().transferred = {};
    WriteProgress simple;
    auto &drain = writes ? *writes : simple;
    drain.begin(Clock::now());
    run.window().close();
    while (run.window().isVisible() && !drain.expired(Clock::now()))
        QTest::qWait(5);
    const auto end = Clock::now();
    if (writes || run.window().isVisible() || drain.expired(end)) {
        const auto state = run.window().scene().rootObject()->property("snapshot").toMap();
        std::printf("shutdown,pending=%d,queued=%d,saved=%d,elapsed_us=%lld,"
                    "expired=%d,visible=%d,http_running=%d,done=%d,unsaved=%s,sqlite=%s\n",
                    drain.pending, writes ? writes->queued : -1, writes ? writes->saved : -1,
                    micros(end, drain.start), int(drain.expired(end)), int(run.window().isVisible()),
                    int(run.httpServer() && run.httpServer()->isRunning()),
                    int(state.value("shutdownDone").toBool()),
                    qUtf8Printable(state.value("unsaved").toString()),
                    qUtf8Printable(state.value("sqliteStatus").toString()));
        std::fflush(stdout);
    }
    require(!drain.expired(end), "Shutdown deadline exceeded");
    require(!run.window().isVisible(), "Unfinished shutdown or unsaved records");
    if (writes)
        require(writes->queued > 0 && writes->queued == writes->saved, "Missing SQLite replies");
}

void seedHistory(const QString &file)
{
    peregon::HistoryStore store;
    require(store.open(file).isEmpty(), "Cannot create history");
    for (unsigned id = 1; id < 120; ++id)
        require(store.append(historySeed(id)).isEmpty(), "Cannot seed history");
}

QString historyKey(int id)
{
    // SQLite's monotonically increasing id differs from the per-run event sequence.
    return id < 120 ? QStringLiteral("02000000-0000-0000-0000-000000000000/%1").arg(id)
                    : QStringLiteral("01000000-0000-0000-0000-000000000000/%1").arg(id - 119);
}

void waitFor(auto ready, const char *message, int timeout = 3000)
{
    QDeadlineTimer deadline(timeout);
    while (!ready() && !deadline.hasExpired())
        QTest::qWait(2);
    require(ready(), message);
}

// Actions enter through the visible window. Wait for a real transfer before
// using the new hit-test geometry, especially after scrolling to the last row.
struct HistoryProbe {
    PanelRun &run;
    QQuickItem *root;
    std::vector<peregon::HistoryRequest> requests;
    std::vector<peregon::Event> queued, saved;
    Time submitted{}, returned{}, dayShown{}, confirmed{}, secondPage{};
    bool invalidRead{};
    std::uint64_t previousTransfer{};
    QString visiblePage;
    bool monitoring{};

    void observeImage(Time at, int n, bool day)
    {
        visiblePage = root->property("historyPage").toString();
        if (!monitoring)
            return;
        if (day && dayShown == Time{})
            dayShown = at;
        if (confirmed == Time{}) {
            const auto *label = root->findChild<QQuickItem *>(QStringLiteral("historyStatus"));
            invalidRead |= !label || !label->isVisible()
                || label->property("text") != QStringLiteral("Чтение истории…")
                || visiblePage != QString::number(requests[1].number)
                || root->property("selectedIndex").toInt() != 49 || n < 301;
        }
        if (visiblePage == QString::number(requests[2].number) && secondPage == Time{})
            secondPage = at;
    }

    explicit HistoryProbe(PanelRun &panel) : run(panel), root(run.window().scene().rootObject())
    {
        run.onRead([this](const auto &request) {
            submitted = Clock::now();
            invalidRead |= QThread::currentThread() != root->thread();
            requests.push_back(request);
        });
        run.onWrite([this](const auto &event, bool committed) {
            (committed ? saved : queued).push_back(event);
            if (committed && saved.size() == 2)
                confirmed = Clock::now();
        });
    }

    QQuickItem *item(const char *name) const
    {
        auto *result = root->findChild<QQuickItem *>(QString::fromLatin1(name));
        require(result && result->isVisible(), "Missing history control");
        return result;
    }

    void transfer() const
    {
        waitFor([&] { return run.window().transfers() > previousTransfer; }, "No response to history action");
    }

    void click(const char *name, bool enabled = true)
    {
        auto *target = item(name);
        require(target->isEnabled() == enabled, "Wrong history control state");
        const auto point = target->mapToScene(target->boundingRect().center()).toPoint();
        previousTransfer = run.window().transfers();
        QTest::mouseClick(&run.window(), Qt::LeftButton, Qt::NoModifier, point);
    }

    void request(const char *name, std::optional<std::int64_t> before)
    {
        const auto previous = requests.size();
        click(name);
        returned = Clock::now();
        require(!invalidRead && requests.size() == previous + 1 && requests.back().before == before,
                "Read not handed off on main thread with expected boundary");
    }

    void rows(int first, int last) const
    {
        const auto value = root->property("historyRows");
        const auto list = value.metaType() == QMetaType::fromType<QJSValue>()
            ? value.value<QJSValue>().toVariant().toList() : value.toList();
        require(root->property("historyOpen").toBool() && list.size() == first - last + 1,
                "Wrong history page length");
        for (const auto &entry : list)
            require(entry.toMap().value("key").toString() == historyKey(first--),
                    "Wrong key, repeated or skipped row on history page");
    }

    void page(int first, int last, bool selected = true) const
    {
        const auto page = QString::number(requests.back().number);
        waitFor([&] { return visiblePage == page; }, "Missing history page", 8000);
        rows(first, last);
        const bool end = last == 1;
        require(item("historyNext")->isEnabled() != end &&
                item("historyStatus")->property("text") == (end ? QStringLiteral("Конец истории")
                                                                 : QStringLiteral("На странице: 50")),
                "Incorrect page end or pending status");
        if (selected) {
            const int index = first >= 71 && last <= 71 ? first - 71 : -1;
            require(item("cardKey")->property("text") == historyKey(71)
                    && root->property("selectedIndex").toInt() == index, "Wrong history selection");
            if (index < 0)
                require(item("outside")->property("text") == QStringLiteral("Вне страницы"),
                        "Missing off-page marker");
        }
    }

    QPoint scrollToLast()
    {
        auto *list = item("listGesture");
        const auto point = list->mapToScene({20, list->height() - 15}).toPoint();
        auto &window = run.window();
        QWheelEvent wheel(point, window.mapToGlobal(point), {0, -4096}, {0, -120},
                          Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
        previousTransfer = window.transfers();
        QCoreApplication::sendEvent(&window, &wheel);
        transfer();
        return point;
    }

    void open()
    {
        waitFor([&] { return saved.size() == 1; }, "Connection did not commit");
        click("screenButton");
        transfer();
        request("historySource", {});
        page(120, 71, false);
        const auto point = scrollToLast();
        previousTransfer = run.window().transfers();
        QTest::mouseClick(&run.window(), Qt::LeftButton, Qt::NoModifier, point);
        transfer();
        require(item("cardKey")->property("text") == historyKey(71)
                && root->property("selectedIndex").toInt() == 49, "Last row did not select 71");
        request("historyRefresh", {});
        page(120, 71);
        const auto last = scrollToLast();
        bool highlighted = false;
        for (auto *row : item("journal")->childItems()) {
            if (row->isVisible() && row->property("selected").toBool()
                && row->mapRectToScene(row->boundingRect()).contains(last))
                highlighted = row->property("itemIndex").toInt() == 49;
        }
        require(highlighted, "Selection 71 lost after refreshing the same page");
    }

    void pending() const
    {
        rows(120, 71);
        require(item("historyStatus")->property("text") == QStringLiteral("Чтение истории…")
                && !item("historyNext")->isEnabled() && item("cardKey")->property("text") == historyKey(71)
                && item("speedAlarm")->property("text").toString().startsWith('!'),
                "Pending read, selection or speed alarm disappeared");
    }

    void readDuringWrite(Time inserted)
    {
        request("historyNext", 71);
        monitoring = true;
        const auto handoff = submitted, back = returned;
        require(inserted <= handoff && handoff <= back && back - inserted <= 500ms,
                "Read action missed first 500 ms of write");
        transfer();
        pending();
        click("themeButton");
        transfer();
        pending();
        require(root->property("dayTheme").toBool(), "Theme did not change during read");
        page(70, 21);
        monitoring = false;
        require(confirmed != Time{} && requests.size() == 3, "Page arrived without commit or extra reads");
        request("historyNext", 21);
        page(20, 1);
        request("historyRefresh", {});
        page(121, 72);
        request("historyNext", 72);
        page(71, 22);
        require(requests.size() == 6, "Unexpected page request count");
        std::printf("history,action_us=%lld,returned_us=%lld,day_us=%lld,ack_us=%lld,page_us=%lld,"
                    "boundary=71,selected=71,pages=120-71/70-21/20-1/121-72/71-22\n",
                    micros(handoff, inserted), micros(back, inserted), micros(dayShown, inserted),
                    micros(confirmed, inserted), micros(secondPage, inserted));
    }

    void checkOverlap(const Trace &trace, const std::vector<Reply> &replies) const
    {
        require(!invalidRead && dayShown != Time{} && dayShown < trace.released
                && trace.released <= confirmed && confirmed <= secondPage,
                "History read, theme change and commit in wrong order");
        const auto images = std::count_if(trace.shown.begin(), trace.shown.end(), [&](const auto &shown) {
            const auto [at, n] = shown;
            return n > 301 && trace.accepted[n] >= dayShown && at < trace.released;
        });
        const auto exchanges = std::count_if(replies.begin(), replies.end(), [&](const Reply &reply) {
            return reply.started >= dayShown && reply.finished < trace.released;
        });
        require(images && exchanges, "No updated image or HTTP reply during pending read");
        std::printf("history,inside_images=%lld,inside_http=%lld\n",
                    static_cast<long long>(images), static_cast<long long>(exchanges));
    }
};

// After the observation window, keep the last published revision available
// until the HTTP thread returns. Neither the client nor server uses GUI events.
// Running additional ticks here could turn the end of a trial into a new loss.
void waitForLastResponse(const std::future<std::vector<Reply>> &client)
{
    if (client.valid())
        require(client.wait_for(2s) == std::future_status::ready, "Final HTTP response timed out");
}

void runMinute(Mode mode, QSize size = {1280, 720})
{
    DisplaySamples samples(mode, size);
    QTemporaryDir dir;
    require(dir.isValid(), "Cannot create isolated directory");
    const auto file = dir.filePath(QStringLiteral("bench.sqlite"));
    Trace trace;
    WriteProgress writes;
    const bool reading = mode == Mode::history;
    const bool card = connectionCard(mode, size);
    if (reading)
        seedHistory(file);
    std::optional<HistoryProbe> history;
    std::promise<Time> inserted;
    auto delay = inserted.get_future();
    PanelRun run(1, {1}, file, 0, [&](peregon::WriteStep step) {
        if (step == peregon::WriteStep::inserted && ++trace.inserts == 2 && mode != Mode::baseline) {
            trace.blocked = Clock::now();
            if (reading)
                inserted.set_value(trace.blocked);
            std::this_thread::sleep_until(trace.blocked + 5s);
            trace.released = Clock::now();
        }
        if (step == peregon::WriteStep::committed)
            ++trace.commits;
        return true;
    }, Clock::now, mode != Mode::baseline ? std::optional<quint16>{0} : std::nullopt);
    observe(run, trace, mode != Mode::baseline);
    if (mode == Mode::dynamic)
        run.onWrite([&](const auto &, bool committed) { writes.observe(committed, Clock::now()); });
    Time measureFrom = Time::max();
    run.window().transferred = [&](Time at, const QImage &pixels) {
        const bool day = reading && run.window().scene().rootObject()->property("dayTheme").toBool();
        const auto n = samples.recognize(pixels, day);
        if ((card || reading) && at >= measureFrom && !samples.cardMatches(pixels, day))
            trace.missingCard = true;
        if (history)
            history->observeImage(at, n, day);
        trace.shown.emplace_back(at, n);
    };
    startPanel(run, size, mode != Mode::baseline);
    if (reading)
        history.emplace(run);
    const auto begin = Clock::now() + 10500ms;
    measureFrom = begin;
    auto sender = std::async(std::launch::async, transmit, run.port(), begin, mode);
    std::future<std::vector<Reply>> client;
    if (mode != Mode::baseline)
        client = std::async(std::launch::async, pollStatus, run.httpPort(), begin, 1200);
    if (history) {
        history->open();
        require(Clock::now() < begin, "History was not ready before measurement");
        waitFor([&] { return delay.wait_for(0ms) == std::future_status::ready; },
                "No delayed speed alarm", 35000);
        history->readDuringWrite(delay.get());
    }
    bool selected = false;
    while (Clock::now() < begin + 60100ms) {
        QTest::qWait(2);
        if (card && !selected && trace.accepted[10] != Time{}) {
            auto *root = run.window().scene().rootObject();
            auto *overview = root->findChild<QQuickItem *>(QStringLiteral("overviewGesture"));
            require(overview, "No overview");
            QTest::mouseClick(&run.window(), Qt::LeftButton, Qt::NoModifier,
                              overview->mapToScene({30, 20}).toPoint());
            selected = true;
        }
        if (card && Clock::now() >= begin) {
            auto *label = run.window().scene().rootObject()->findChild<QQuickItem *>(QStringLiteral("cardTitle"));
            require(label && label->isVisible() && label->property("text") == QStringLiteral("Подключение"),
                    "Missing warm-up card");
        }
    }
    waitForLastResponse(client);
    stopPanel(run, mode == Mode::dynamic ? &writes : nullptr);
    require(!trace.missingCard, "Expected event card missing on a measured transfer");
    const auto sent = sender.get();
    checkSeries(trace, sent, mode);
    if (client.valid()) {
        const auto replies = client.get();
        checkHttp(trace, replies, mode);
        if (history)
            history->checkOverlap(trace, replies);
    }
    const auto disk = checkDisk(file, trace, mode);
    if (history) {
        require(history->queued.size() == 2 && history->saved.size() == 2
                && history->saved[1].run_id == disk[1].run_id
                && history->saved[1].sequence == 2 && history->saved[1].frame_number == 301
                && history->saved[1].type == peregon::EventType::speed_on, "Wrong history write confirmation");
        std::printf("history,id=121,sequence=2,frame=301,committed=1\n");
    }
    if (mode != Mode::baseline)
        std::printf("sqlite,run=01000000-0000-0000-0000-000000000000,sequence=2,frame=301,"
                    "begin_us=%lld,end_us=%lld,committed=1\n",
                    micros(trace.blocked, sent[100].started), micros(trace.released, sent[100].started));
}

enum class DuringRead { repeat, refresh, closeJournal, leaveBriefly, leaveUntilReply, quit };

// These short probes use a paused trip clock to isolate navigation from loss
// timeouts. The measured minute above always uses the real steady clock.
void historyVariation(DuringRead action)
{
    QTemporaryDir dir;
    require(dir.isValid(), "Cannot create read-cancellation directory");
    const auto file = dir.filePath(QStringLiteral("history.sqlite"));
    seedHistory(file);
    QSemaphore inserted, release;
    int writes{};
    PanelRun run(1, {1}, file, 0, [&](peregon::WriteStep step) {
        if (step == peregon::WriteStep::inserted && ++writes == 2) {
            inserted.release();
            return release.tryAcquire(1, 10000);
        }
        return true;
    }, [] { return Time{}; });
    startPanel(run, {1280, 720}, false);
    HistoryProbe history(run);
    run.window().transferred = [&](Time at, const QImage &) { history.observeImage(at, 0, false); };
    QUdpSocket sender;
    const auto send = [&](const char *hex) {
        const auto bytes = QByteArray::fromHex(hex);
        require(sender.writeDatagram(bytes, QHostAddress::LocalHost, run.port()) == bytes.size(),
                "Cannot send history trigger");
    };
    send("50470100000000010226003c000002080c1c001e0001f684"); // 55.0/60
    history.open();
    send("50470100000000020262003c000002080c1c001e00014adc"); // 61.0/60
    waitFor([&] { return inserted.available() > 0; }, "Speed alarm did not reach SQLite");
    history.request("historyNext", 71);
    history.transfer();
    history.pending();
    if (action == DuringRead::repeat) {
        history.click("historyNext", false);
        history.pending();
        require(history.requests.size() == 3, "Repeated click started a second read");
    } else if (action == DuringRead::refresh) {
        history.request("historyRefresh", {});
        history.pending();
    } else if (action == DuringRead::closeJournal) {
        history.click("toggleJournal");
        history.transfer();
    } else if (action == DuringRead::quit) {
        send("5047010000000003024e003c000002080c1c001e0001c7bf"); // 59.0/60
        waitFor([&] { return history.queued.size() == 3; }, "Speed-off event not queued");
        require(history.queued.back().type == peregon::EventType::speed_off, "Wrong pending event");
        run.window().close();
        require(!run.port() && run.window().isVisible() && history.saved.size() == 1
                && !history.root->property("historyOpen").toBool(), "Quit did not cancel pending read");
        const auto releasedAt = Clock::now();
        release.release();
        waitFor([&] { return !run.window().isVisible(); }, "Waiting for page blocked exit", 10000);
        require(Clock::now() - releasedAt < 10s, "Exit after page cancellation was late");
        require(history.queued.size() == 3 && history.saved.size() == 3
                && history.saved[1].type == peregon::EventType::speed_on
                && history.saved[2].type == peregon::EventType::speed_off, "Unfinished writes at shutdown");
        peregon::HistoryStore reader;
        require(reader.open(file).isEmpty(), "Cannot reopen shutdown history");
        const auto page = reader.read({1, 1, {}});
        require(page.error.empty() && page.rows.size() == 50 && page.rows[0].id == 122
                && page.rows[0].event.type == peregon::EventType::speed_off && page.rows[1].id == 121
                && page.rows[1].event.type == peregon::EventType::speed_on, "Wrong order on disk at exit");
        return;
    } else {
        history.click("screenButton");
        history.transfer();
        require(!history.root->property("diagnostics").toBool(), "Could not leave diagnostics");
        if (action == DuringRead::leaveBriefly) {
            history.click("screenButton");
            history.transfer();
            history.pending();
        }
    }
    release.release();
    waitFor([&] { return history.saved.size() == 2; }, "Alarm did not commit");
    if (action == DuringRead::leaveUntilReply) {
        waitFor([&] { return history.visiblePage == QString::number(history.requests.back().number); },
                "Hidden history did not receive current page");
        require(!history.root->property("diagnostics").toBool(), "Hidden reply reopened diagnostics");
        history.click("screenButton");
        history.transfer();
    }
    if (action == DuringRead::closeJournal) {
        require(!history.root->property("journalOpen").toBool()
                && !history.root->property("historyOpen").toBool(), "Journal reopened after close");
        history.click("toggleJournal");
        history.transfer();
        history.request("historySource", {});
    }
    if (action == DuringRead::refresh || action == DuringRead::closeJournal) {
        const bool selected = action == DuringRead::refresh;
        history.page(121, 72, selected);
        history.request("historyNext", 72);
        history.page(71, 22, selected);
    } else {
        history.page(70, 21);
        history.request("historyNext", 21);
        history.page(20, 1);
    }
    stopPanel(run);
}

void historyVariations()
{
    using enum DuringRead;
    for (auto action : {repeat, refresh, closeJournal, leaveBriefly, leaveUntilReply, quit})
        historyVariation(action);
    std::printf("history,pending=repeat/refresh/close/return-before/return-after/quit\n");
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
        client = std::async(std::launch::async, pollStatus, run.httpPort(), begin, outageRequests);
    // The first two commits happen before the five-second hold. Leave room for
    // them while keeping the panel and both ends of the measurement live.
    while (Clock::now() < begin + outageDuration)
        QTest::qWait(2);
    while (sender.wait_for(0s) != std::future_status::ready) {
        require(Clock::now() < begin + outageDuration + 2s, "UDP series did not finish");
        QTest::qWait(2);
    }
    waitForLastResponse(client);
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
                stamp(sent[4].started), stamp(screen.lost), stamp(screen.restored), load ? outageRequests : 0,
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
        else if (mode == "baseline-small")
            runMinute(Mode::baseline, {1024, 768});
        else if (mode == "history") {
            runMinute(Mode::history);
            historyVariations();
        } else if (mode == "history-small")
            runMinute(Mode::history, {1024, 768});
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
            throw std::runtime_error("Use calibrate, baseline, baseline-small, load, dynamic, dynamic-small, history, history-small, outage-check, outages or outages-load");
    } catch (const std::exception &error) {
        std::fflush(stdout);
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
