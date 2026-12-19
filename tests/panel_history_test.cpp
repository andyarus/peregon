#include "panel_run.hpp"
#include "status_json.hpp"

#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkProxy>
#include <QTcpServer>
#include <QTcpSocket>

#include <QDeadlineTimer>
#include <QGuiApplication>
#include <QQuickItem>
#include <QSemaphore>
#include <QSGRendererInterface>
#include <QTemporaryDir>
#include <QTest>
#include <QUdpSocket>

#include <atomic>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <source_location>

namespace {
using namespace peregon;
using namespace std::chrono_literals;

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "panel_history_test.cpp:%d: %s\n", __LINE__, #condition); \
    std::exit(EXIT_FAILURE); \
} } while (false)

void until(auto done, std::source_location caller = std::source_location::current())
{
    QDeadlineTimer deadline(8000);
    while (!done() && !deadline.hasExpired())
        QTest::qWait(5);
    if (!done()) {
        std::fprintf(stderr, "panel_history_test.cpp:%u: timeout in %s after 8000 ms\n",
                     static_cast<unsigned>(caller.line()), caller.function_name());
        std::exit(EXIT_FAILURE);
    }
}

QQuickItem *findItem(QQuickItem *item, const QString &name)
{
    if (!item || item->objectName() == name)
        return item;
    for (auto *child : item->childItems())
        if (auto *found = findItem(child, name))
            return found;
    return nullptr;
}

QQuickItem *item(PanelRun &run, const char *name)
{
    return findItem(run.window().scene().rootObject(), QString::fromLatin1(name));
}

QString text(PanelRun &run, const char *name)
{
    auto *label = item(run, name);
    return label && label->isVisible() ? label->property("text").toString() : QString{};
}

void press(PanelRun &run, const char *name)
{
    auto *target = item(run, name);
    CHECK(target && target->isVisible() && target->isEnabled());
    const auto point = target->mapToScene({target->width() / 2, target->height() / 2}).toPoint();
    QTest::mouseClick(&run.window(), Qt::LeftButton, Qt::NoModifier, point);
}

void start(PanelRun &run)
{
    run.start();
    until([&] { return run.port() && run.window().transfers() > 0; });
    CHECK(text(run, "status") == QStringLiteral("Ожидание данных"));
}

void sendFrame(PanelRun &run, unsigned index)
{
    // Session 1, limit 60, doors closed. Connected, over limit, back below limit.
    static const char *packets[]{
        "50470100000000010226003c000002080c1c001e0001f684",
        "50470100000000020262003c000002080c1c001e00014adc",
        "5047010000000003024e003c000002080c1c001e0001c7bf"};
    const QString speeds[]{QStringLiteral("55,0"), QStringLiteral("61,0"), QStringLiteral("59,0")};
    QUdpSocket sender;
    auto packet = QByteArray::fromHex(packets[index]);
    CHECK(sender.writeDatagram(packet, QHostAddress::LocalHost, run.port()) == packet.size());
    until([&] { return text(run, "speed") == speeds[index]; });
}

QJsonObject queryStatus(PanelRun &run)
{
    QTcpSocket client;
    client.setProxy(QNetworkProxy{QNetworkProxy::NoProxy});
    client.connectToHost(QHostAddress::LocalHost, run.httpPort());
    const QByteArray get("GET /api/v1/status HTTP/1.1\r\nHost: localhost\r\n\r\n");
    CHECK(client.write(get) == get.size());
    until([&] { return client.state() == QAbstractSocket::UnconnectedState; });
    const auto response = client.readAll();
    CHECK(response.startsWith("HTTP/1.1 200 OK\r\n"));
    const auto doc = QJsonDocument::fromJson(response.mid(response.indexOf("\r\n\r\n") + 4));
    CHECK(doc.isObject());
    const auto json = doc.object();
    CHECK(text(run, "diagnosticsTitle") == QStringLiteral("Текущий запуск · ревизия %1")
              .arg(json.value("revision").toInteger(-1)));
    return json;
}

void jsonFields()
{
    TripModel model(65535, {});
    const InputTime now{};
    CHECK(model.ingest({UINT32_MAX, 65535, 615, 60, -25, 480, 3100, 850, true}, now)
          == IngestResult::accepted);
    auto trip = model.snapshot();
    trip.rejected = {1, 2, 3, 4, 5, 6, 7, 8, 9};
    PanelSourceStatus source{true, 45454, {}, 123};
    source.storage.history.insert(QStringLiteral("available"), true);
    source.storage.unsaved = 14;
    const auto json = QJsonDocument::fromJson(statusJson(trip, {{}, 11, 12, 13, true}, source)).object();
    CHECK(json.value("session").toInt() == 65535 && json.value("frame").toInteger() == UINT32_MAX);
    CHECK(json.value("revision").toInt() == 123 && json.value("age_ms").toInt(-1) == 0);
    CHECK(json.value("accepted_frames").toInt() == 1 && json.value("unsaved_events").toInt() == 14);
    CHECK(json.value("sqlite") == QStringLiteral("degraded") && json.value("input_fault").toBool());
    CHECK(json.value("discarded_after_pause").toInt() == 11);
    CHECK(json.value("discarded_after_error").toInt() == 12 && json.value("source_errors").toInt() == 13);
    const QJsonObject rejections{{"length", 1}, {"signature", 2}, {"version", 3}, {"flags", 4},
        {"crc", 5}, {"range", 6}, {"session", 7}, {"duplicate", 8}, {"old_or_ambiguous", 9}};
    CHECK(json.value("rejected").toObject() == rejections);
    const QJsonObject readings{{"speed_tenths_kmh", 615}, {"speed_limit_kmh", 60},
        {"effort_percent", -25}, {"pressure_kpa", 480}, {"voltage_v", 3100},
        {"distance_m", 850}, {"doors_open", true}};
    CHECK(json.value("readings").toObject() == readings);
    for (const auto key : {"speed", "doors"})
        CHECK(json.value("alarms").toObject().value(key) == QStringLiteral("active"));
    model.advance(now + 1500ms);
    const auto lost = QJsonDocument::fromJson(statusJson(model.snapshot(), {}, source)).object();
    CHECK(lost.value("readings").isNull());
    for (const auto key : {"speed", "doors"})
        CHECK(lost.value("alarms").toObject().value(key) == QStringLiteral("unconfirmed"));
}

void panelStatus(const QString &file)
{
    InputTime now{};
    PanelRun run(1, {5}, file, 0, {}, [&] { return now; }, 0);
    start(run);
    CHECK(run.httpPort());
    press(run, "screenButton");
    auto json = queryStatus(run);
    auto nextRevision = [&] {
        const auto previous = json.value("revision").toInteger(-1);
        json = queryStatus(run);
        CHECK(previous >= 0 && json.value("revision").toInteger(-1) > previous);
        CHECK(queryStatus(run) == json);
    };
    CHECK(json.value("connection") == QStringLiteral("waiting"));
    CHECK(json.value("age_ms").isNull() && json.value("frame").isNull());
    CHECK(json.value("readings").isNull() && json.value("sqlite") == QStringLiteral("ready"));
    for (const auto key : {"discarded_after_pause", "discarded_after_error", "source_errors",
                           "accepted_frames", "unsaved_events"})
        CHECK(json.value(key).toInteger(-1) == 0);
    sendFrame(run, 0);
    nextRevision();
    CHECK(json.value("connection") == QStringLiteral("live"));
    CHECK(json.value("readings").toObject().value("speed_tenths_kmh").toInt() == 550);
    // A duplicate proves the dispatcher ran without renewing frame freshness.
    // Advancing 1505 ms in one jump would instead exercise the pause drain.
    now += 1000ms;
    sendFrame(run, 0);
    until([&] {
        auto *counter = findItem(run.window().scene().rootObject(), QStringLiteral("counterДубликаты"));
        return counter && counter->property("text").toString() == QStringLiteral("1");
    });
    nextRevision();
    CHECK(json.value("rejected").toObject().value("duplicate").toInt() == 1);
    CHECK(json.value("age_ms").toInt() == 1000);
    now += 505ms;
    until([&] { return text(run, "status") == QStringLiteral("Нет связи"); });
    nextRevision();
    CHECK(json.value("age_ms").toInt() == 1505 && json.value("readings").isNull());
    CHECK(json.value("connection") == QStringLiteral("lost") && json.value("frame").toInt() == 1);
    sendFrame(run, 1);
    nextRevision();
    CHECK(json.value("connection") == QStringLiteral("live"));
    CHECK(json.value("accepted_frames").toInt() == 2 && json.value("frame").toInt() == 2);

    // Freeze service for an entire freshness interval. The queued frame must be discarded.
    now += 1500ms;
    QUdpSocket sender;
    const auto queued = QByteArray::fromHex("5047010000000003024e003c000002080c1c001e0001c7bf");
    CHECK(sender.writeDatagram(queued, QHostAddress::LocalHost, run.port()) == queued.size());
    until([&] {
        auto *counter = findItem(run.window().scene().rootObject(), QStringLiteral("counterПосле паузы"));
        return counter && counter->property("text").toString() == QStringLiteral("1");
    });
    nextRevision();
    CHECK(json.value("discarded_after_pause").toInt() == 1);
    CHECK(json.value("accepted_frames").toInt() == 2 && json.value("frame").toInt() == 2);
    run.window().close();
    until([&] { return !run.window().isVisible(); });
}

void occupiedPorts(const QString &file)
{
    QTcpServer occupied;
    occupied.setProxy(QNetworkProxy{QNetworkProxy::NoProxy});
    CHECK(occupied.listen(QHostAddress::LocalHost, 0));
    PanelRun first(1, {6}, file, 0, {}, [] { return InputTime{}; }, occupied.serverPort());
    start(first);
    CHECK(!first.httpPort());
    sendFrame(first, 0);
    press(first, "screenButton");
    CHECK(text(first, "serviceHTTP").contains(QStringLiteral("Ошибка")));
    PanelRun second(1, {7}, file, first.port(), {}, [] { return InputTime{}; }, 0);
    second.start();
    until([&] { return second.window().transfers() > 0; });
    CHECK(!second.port() && second.httpPort());
    press(second, "screenButton");
    const auto json = queryStatus(second);
    CHECK(json.value("connection") == QStringLiteral("input_error"));
    CHECK(json.value("readings").isNull() && json.value("accepted_frames").toInt(-1) == 0);
    second.window().close();
    first.window().close();
    until([&] { return !first.window().isVisible() && !second.window().isVisible(); });
}

void closeWithPending(const QString &file, bool fail, bool second, int clients = 0,
                      bool checkIndependentStop = false)
{
    QSemaphore blocked, resume;
    std::atomic<int> commits{};
    int inserts = 0;
    InputTime now{};
    PanelRun run(1, {1}, file, 0, [&](WriteStep step) {
        if (step == WriteStep::committed)
            ++commits;
        if (step == WriteStep::inserted && ++inserts == 2) {
            blocked.release();
            CHECK(resume.tryAcquire(1, 15000));
            return !fail;
        }
        return true;
    }, [&] { return now; }, clients ? std::optional<quint16>{0} : std::nullopt);
    start(run);
    sendFrame(run, 0);
    until([&] { return commits == 1; });
    now += 100ms;
    sendFrame(run, 1);
    CHECK(blocked.tryAcquire(1, 5000));
    now += 100ms;
    if (second)
        sendFrame(run, 2);
    int active = 0, partial = 0;
    if (clients) {
        QObject::connect(run.httpServer(), &StatusServer::clientsChanged, &run.window(),
                         [&](int count) { active = count; });
        QObject::connect(run.httpServer(), &StatusServer::partialRequest, &run.window(),
                         [&] { ++partial; });
    }
    std::array<QTcpSocket, 8> sockets;
    for (int i = 0; i < clients; ++i) {
        sockets[i].setProxy(QNetworkProxy{QNetworkProxy::NoProxy});
        sockets[i].connectToHost(QHostAddress::LocalHost, run.httpPort());
        CHECK(sockets[i].write("GET /api/v1/status HTTP/1.1\r\n") > 0);
    }
    until([&] { return active == clients && partial == clients; });
    run.window().close();
    CHECK(run.window().isVisible() && !run.port() && commits == 1);
    CHECK(!text(run, "shutdownStatus").isEmpty() && text(run, "speed").isEmpty());
    if (checkIndependentStop) {
        // Separate from the timed release case. Keep SQLite blocked longer
        // than HTTP shutdown, but never allow the socket timeout to count.
        QDeadlineTimer deadline(2000);
        until([&] { return !active || deadline.hasExpired(); });
        CHECK(!active && !deadline.hasExpired() && run.window().isVisible() && commits == 1);
    }
    now += 1500ms;
    resume.release();
    if (fail) {
        until([&] { return run.window().finalStatusShown() && !text(run, "shutdownClose").isEmpty(); });
        CHECK(text(run, "shutdownUnsaved") == QStringLiteral("Несохранённых событий: 1"));
        run.window().close();
    }
    until([&] { return !run.window().isVisible(); });
    CHECK(commits == 2 + int(second) - int(fail));
    CHECK(active == 0);
    for (int i = 0; i < clients; ++i)
        until([&] { return sockets[i].state() == QAbstractSocket::UnconnectedState; });
    HistoryStore reader;
    CHECK(reader.open(file).isEmpty());
    const auto saved = reader.read({1, 1, {}});
    CHECK(saved.error.empty() && saved.rows.size() == std::size_t(commits.load()));
    CHECK(saved.rows.back().event.type == EventType::connected);
    if (!fail)
        CHECK(saved.rows[std::size_t(second)].event.type == EventType::speed_on);
    if (second)
        CHECK(saved.rows.front().event.type == EventType::speed_off);
}

void restart(const QString &file)
{
    PanelRun run(2, {2}, file, 0);
    start(run);
    press(run, "screenButton");
    CHECK(text(run, "latest").endsWith(QStringLiteral("—")));
    press(run, "historySource");
    until([&] { return text(run, "diagnosticEvent0").startsWith(QStringLiteral("#3 ")); });
    // The gesture must use the page actually transferred to the visible window.
    const auto transfers = run.window().transfers();
    press(run, "themeButton");
    until([&] { return run.window().transfers() > transfers; });
    press(run, "row1");
    CHECK(text(run, "cardTitle") == QStringLiteral("Превышение скорости"));
    CHECK(text(run, "cardOrigin").contains(QStringLiteral("Копия при чтении")));
    CHECK(text(run, "cardOrigin").contains(QStringLiteral("На момент события")));
    const auto key = text(run, "cardKey");
    CHECK(!key.isEmpty());
    press(run, "historyRefresh");
    until([&] { return text(run, "historyStatus") == QStringLiteral("Конец истории"); });
    CHECK(text(run, "cardKey") == key);
    press(run, "historySource");
    CHECK(text(run, "cardKey").isEmpty() && text(run, "diagnosticEvent0").isEmpty());
    run.window().close();
    until([&] { return !run.window().isVisible(); });
}

void combinedFailures(const QString &file)
{
    QSemaphore paused, release;
    int inserts = 0;
    std::atomic<int> commits{};
    bool ready = false;
    HistorySession session(file, [&](WriteStep step) {
        if (step == WriteStep::committed)
            ++commits;
        if (step == WriteStep::inserted && ++inserts == 1) {
            paused.release();
            CHECK(release.tryAcquire(1, 10000));
            return false;
        }
        return true;
    });
    QObject::connect(&session, &HistorySession::initialized, [&] { ready = true; });
    session.start();
    until([&] { return ready; });
    TripModel model(1, {4});
    model.onEvent([&](const Event &e) { session.record(e); });
    auto ingest = [&](unsigned n, unsigned speed, bool doors) {
        CHECK(model.ingest({n, 1, speed, 60, 0, 520, 3100, 30, doors},
                           InputTime{} + std::chrono::milliseconds{n}) == IngestResult::accepted);
    };
    ingest(0, 420, false);
    CHECK(paused.tryAcquire(1, 5000));
    for (unsigned n = 1; n <= 255; ++n)
        ingest(n, 420, n % 2);
    ingest(256, 610, false);
    CHECK(model.journal()[0].type == EventType::speed_on);
    CHECK(model.journal()[1].type == EventType::doors_off);
    CHECK(session.status().unsaved == 1);
    // Observe progress on the GUI thread. Each successful SQLite commit
    // must produce a distinct acknowledgement after the initial rollback.
    int acknowledged = 0;
    session.observedWrite = [&](const Event &event, bool saved) {
        if (saved) {
            ++acknowledged;
            CHECK(event.sequence == static_cast<unsigned>(acknowledged + 1));
        }
    };
    release.release();
    while (acknowledged < 256) {
        const int before = acknowledged;
        until([&] { return acknowledged > before; });
    }
    CHECK(acknowledged == 256 && commits == 256 && session.status().unsaved == 2);
    session.observedWrite = {};
    ingest(257, 590, false);
    session.shutdown();
    until([&] { return session.status().done; });
    CHECK(session.status().unsaved == 2 && commits == 257);
    CHECK(session.status().sqliteStatus.contains(QStringLiteral("Переполнение")));
    CHECK(session.status().sqliteStatus.contains(QStringLiteral("Ошибка записи")));
    HistoryStore reader;
    CHECK(reader.open(file).isEmpty());
    std::optional<std::int64_t> before;
    unsigned expected = 259;
    do {
        const auto page = reader.read({1, 1, before});
        CHECK(page.error.empty());
        for (const auto &row : page.rows) {
            CHECK(row.event.sequence == expected);
            expected = expected == 259 ? 257 : expected - 1;
        }
        if (page.rows.size() < history_page_size)
            break;
        before = page.rows.back().id;
    } while (expected > 0);
    CHECK(expected == 1);
}

void unavailable(const QString &directory)
{
    PanelRun run(1, {3}, directory, 0, {}, [] { return InputTime{}; });
    start(run);
    CHECK(text(run, "storageWarning").contains(QStringLiteral("недоступна")));
    for (unsigned n = 0; n < 3; ++n)
        sendFrame(run, n);
    press(run, "screenButton");
    CHECK(item(run, "historySource") && !item(run, "historySource")->isEnabled());
    CHECK(text(run, "diagnosticEvent0").startsWith(QStringLiteral("#3 ")));
    CHECK(text(run, "storageWarning").endsWith(QStringLiteral("3")));
    run.window().close();
    run.window().close(); // A second request before the final buffer is shown cannot acknowledge it.
    CHECK(run.window().isVisible());
    until([&] { return run.window().finalStatusShown() && !text(run, "shutdownClose").isEmpty(); });
    CHECK(text(run, "shutdownUnsaved") == QStringLiteral("Несохранённых событий: 3"));
    run.window().close();
    until([&] { return !run.window().isVisible(); });
}

} // namespace

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    app.setQuitOnLastWindowClosed(false);
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    QTemporaryDir dir;
    CHECK(dir.isValid());
    const auto file = dir.filePath(QStringLiteral("restart.db"));
    closeWithPending(file, false, true);
    restart(file);
    closeWithPending(dir.filePath(QStringLiteral("last.db")), false, false);
    closeWithPending(dir.filePath(QStringLiteral("failure.db")), true, true);
    combinedFailures(dir.filePath(QStringLiteral("overflow.db")));
    unavailable(dir.path());
    closeWithPending(dir.filePath(QStringLiteral("client.db")), false, false, 1);
    closeWithPending(dir.filePath(QStringLiteral("clients.db")), false, false, 8);
    closeWithPending(dir.filePath(QStringLiteral("independent.db")), false, false, 8, true);
    jsonFields();
    panelStatus(dir.filePath(QStringLiteral("http.db")));
    occupiedPorts(dir.filePath(QStringLiteral("ports.db")));
}
