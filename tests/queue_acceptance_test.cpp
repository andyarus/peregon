#include "event_card.hpp"
#include "panel_run.hpp"

#include <QDeadlineTimer>
#include <QGuiApplication>
#include <QJSValue>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkProxy>
#include <QQuickItem>
#include <QSemaphore>
#include <QSGRendererInterface>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QUdpSocket>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <source_location>
#include <string_view>
#include <vector>

namespace {
using namespace peregon;
using namespace std::chrono_literals;

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "queue_acceptance_test.cpp:%d: %s\n", __LINE__, #condition); \
    std::exit(EXIT_FAILURE); \
} } while (false)

void until(auto done, std::source_location caller = std::source_location::current())
{
    QDeadlineTimer deadline(10000);
    while (!done()) {
        if (deadline.hasExpired()) {
            std::fprintf(stderr, "queue_acceptance_test.cpp:%u: timeout\n", unsigned(caller.line()));
            std::exit(EXIT_FAILURE);
        }
        QTest::qWait(1);
    }
}

// One datagram at a time with the same session, speed limit and auxiliary readings.
void send(QUdpSocket &sender, quint16 port, unsigned frame, int speed, bool doors)
{
    std::array<std::uint8_t, 24> bytes{'P', 'G', 1, std::uint8_t(doors)};
    auto put = [&](int offset, unsigned value) {
        bytes[offset] = std::uint8_t(value >> 8);
        bytes[offset + 1] = std::uint8_t(value);
    };
    put(6, frame);
    put(8, speed);
    put(10, 60);
    put(14, 520);
    put(16, 3100);
    put(18, 30);
    put(20, 1);
    std::uint16_t crc = 0xffff;
    for (int i = 0; i < 22; ++i) {
        crc ^= bytes[i] << 8;
        for (int bit = 0; bit < 8; ++bit)
            crc = std::uint16_t((crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0));
    }
    put(22, crc);
    CHECK(sender.writeDatagram(reinterpret_cast<const char *>(bytes.data()), 24,
                               QHostAddress::LocalHost, port) == 24);
}

QJsonObject status(quint16 port)
{
    QTcpSocket socket;
    socket.setProxy(QNetworkProxy{QNetworkProxy::NoProxy});
    socket.connectToHost(QHostAddress::LocalHost, port);
    const QByteArray get("GET /api/v1/status HTTP/1.1\r\nHost: localhost\r\n\r\n");
    CHECK(socket.write(get) == get.size());
    until([&] { return socket.state() == QAbstractSocket::UnconnectedState; });
    const auto response = socket.readAll();
    CHECK(response.startsWith("HTTP/1.1 200 OK\r\n"));
    const auto separator = response.indexOf("\r\n\r\n");
    CHECK(separator > 0);
    const auto doc = QJsonDocument::fromJson(response.mid(separator + 4));
    CHECK(doc.isObject());
    return doc.object();
}

QString visible(QQuickItem *item, const QString &name)
{
    if (item->objectName() == name && item->isVisible())
        return item->property("text").toString();
    for (auto *child : item->childItems()) {
        const auto text = visible(child, name);
        if (!text.isEmpty())
            return text;
    }
    return {};
}

void checkPanel(PanelRun &run, const PanelSourceStatus &source, const std::vector<Event> &events,
                unsigned frame, bool doors, bool speed, int losses)
{
    auto &window = run.window();
    const auto previous = window.transfers();
    window.requestUpdate();
    until([&] { return window.transfers() > previous; });
    const auto json = status(run.httpPort());
    CHECK(json.value("revision").toInteger(-1) == qint64(source.revision));
    CHECK(json.value("connection") == QStringLiteral("live"));
    CHECK(json.value("frame").toInteger(-1) == frame);
    CHECK(json.value("accepted_frames").toInteger(-1) == frame);
    CHECK(json.value("unsaved_events").toInteger(-1) == losses);
    CHECK(json.value("sqlite") == (losses ? QStringLiteral("degraded") : QStringLiteral("ready")));
    const auto alarms = json.value("alarms").toObject();
    CHECK(alarms.value("doors") == (doors ? QStringLiteral("active") : QStringLiteral("inactive")));
    CHECK(alarms.value("speed") == (speed ? QStringLiteral("active") : QStringLiteral("inactive")));
    auto *root = window.scene().rootObject();
    CHECK(visible(root, "status") == QStringLiteral("На связи"));
    CHECK(visible(root, "doorsAlarm") == (doors ? QStringLiteral("!  Двери открыты в движении")
                                                : QStringLiteral("✓  Двери открыты в движении")));
    CHECK(visible(root, "speedAlarm") == (speed ? QStringLiteral("!  Превышение скорости")
                                                : QStringLiteral("✓  Превышение скорости")));
    CHECK(source.storage.unsaved == std::uint64_t(losses));
    CHECK(visible(root, "storageWarning") == (losses
        ? QStringLiteral("Не сохранено событий · %1").arg(losses) : QString{}));
    CHECK(source.storage.sqliteStatus.contains(QStringLiteral("Переполнение")) == (losses > 0));
    CHECK(source.storage.sqliteStatus.contains(QStringLiteral("Ошибка записи")) == (losses == 2));

    // framePresented captures the immutable current journal of the last transfer.
    auto displayed = root->property("presented");
    if (displayed.metaType() == QMetaType::fromType<QJSValue>())
        displayed = displayed.value<QJSValue>().toVariant();
    const auto rows = displayed.toMap().value("rows").toList();
    const int size = events.size() < 200 ? int(events.size()) : 200;
    CHECK(rows.size() == size);
    for (int i = 0; i < size; ++i)
        CHECK(rows[i].toMap() == eventCard(events[events.size() - 1 - i]));
}

// Traverse all pages including the oldest row. Compare full event keys, UTC
// at SQLite precision and frame facts, skipping only the specified losses.
void checkDisk(const QString &file, const std::vector<Event> &events, bool rollback, int last)
{
    HistoryStore reader;
    CHECK(reader.open(file).isEmpty());
    std::optional<std::int64_t> before;
    int label = last;
    for (;;) {
        const auto page = reader.read({1, 1, before});
        CHECK(page.error.empty());
        for (const auto &row : page.rows) {
            if (label == 257)
                --label;
            CHECK(label >= int(rollback));
            CHECK(!before || row.id < *before);
            before = row.id;
            const auto &expected = events[label--];
            CHECK(row.event.type == expected.type);
            CHECK(eventCard(row.event) == eventCard(expected));
        }
        if (page.rows.size() < history_page_size)
            break;
    }
    CHECK(label == int(rollback) - 1);
}

void exercise(const char *name, const QString &file)
{
    const std::string_view mode(name);
    const bool rollback = mode == "rollback";
    const bool pair = mode == "pair" || rollback;
    const bool busy = mode == "busy" || rollback;
    const bool refill = mode == "refill";
    CHECK(mode == "idle" || pair || busy || refill);

    // A is label zero. SQL and dequeue callbacks execute on the worker.
    // Timeouts fail the process, never release an unverified hold.
    QSemaphore paused, resume;
    auto hold = [&] {
        paused.release();
        CHECK(resume.tryAcquire(1, 60000));
    };
    std::atomic<int> taken{}, commits{};
    std::atomic<std::size_t> waiting{};
    int inserts = 0;
    auto observe = [&](WriteStep step) {
        if (step == WriteStep::committed)
            ++commits;
        if (step == WriteStep::inserted) {
            ++inserts;
            if ((busy && inserts == 1) || (refill && inserts == 2)) {
                hold();
                return !rollback;
            }
        }
        return true;
    };

    InputTime now{};
    PanelSourceStatus source;
    std::vector<Event> events;
    unsigned accepted = 0;
    int saved = 0;
    const RunId runId{33};
    PanelRun run(1, runId, file, 0, observe, [&] { return now; }, 0);
    run.observeQueue({
        [&](const Event &event, std::size_t depth, bool ok) {
            const int label = int(events.size());
            std::printf("%d,%llu,%u,%d,%zu,%d\n", label,
                        static_cast<unsigned long long>(event.sequence),
                        unsigned(event.frame_number), int(event.type), depth, int(ok));
            CHECK(event.sequence == events.size() + 1 && event.run_id == runId && event.session == 1);
            CHECK(ok == (label != 257));
            int expected = label;
            if (label == 0)
                expected = 1;
            if (label == 257 || label == 258)
                expected = (label == 257 || refill) ? 256 : 1;
            CHECK(depth == std::size_t(expected));
            events.push_back(event);
        },
        [&](const Event &event, std::size_t depth) {
            const int index = taken++;
            CHECK(event.sequence == std::uint64_t(index < 257 ? index + 1 : 259));
            waiting = depth;
        },
        [&](const Event &event) {
            if (!busy && event.sequence == 1)
                hold(); // A committed and its acknowledgement was posted.
        }});
    run.onAccepted([&](std::uint32_t frame, InputTime) {
        ++accepted;
        CHECK(frame == accepted);
    });
    run.onWrite([&](const Event &event, bool written) {
        if (written) {
            const int label = saved + int(rollback);
            CHECK(event.sequence == std::uint64_t(label == 257 ? 259 : label + 1));
            ++saved;
        }
    });
    run.window().presentedState = [&](const auto &, const auto &, const auto &status) {
        source = status;
    };
    run.start();
    until([&] { return run.port() && run.httpPort() && run.window().transfers(); });
    CHECK(source.storage.unsaved == 0 && events.empty() && taken == 0);

    QUdpSocket sender;
    sender.setProxy(QNetworkProxy{QNetworkProxy::NoProxy});
    unsigned frame = 0;
    auto input = [&](int speed, bool doors, std::initializer_list<EventType> types) {
        const auto start = events.size();
        now += 100ms;
        send(sender, run.port(), ++frame, speed, doors);
        until([&] { return accepted == frame; });
        CHECK(events.size() == start + types.size());
        auto i = start;
        for (auto type : types) {
            const auto &event = events[i++];
            CHECK(event.type == type && event.frame_number == frame);
            const auto *facts = std::get_if<FrameFacts>(&event.facts);
            CHECK(facts && facts->speed_tenths_kmh == speed && facts->speed_limit_kmh == 60);
            CHECK(facts->doors_open == doors);
        }
    };
    auto drain = [&](int expected) {
        while (saved < expected) {
            const int previous = saved;
            until([&] { return saved > previous; });
        }
        CHECK(saved == expected && commits == expected && waiting == 0);
        CHECK(taken == expected + int(rollback));
    };

    std::puts("label,sequence,frame,kind,depth,accepted");
    input(420, false, {EventType::connected});
    CHECK(paused.tryAcquire(1, 10000));
    if (!busy)
        drain(1);
    CHECK(taken == 1 && waiting == 0 && commits == int(!busy) && saved == int(!busy));
    checkPanel(run, source, events, frame, false, false, 0);
    for (int label = 1; label <= 255; ++label) {
        const bool doors = label % 2;
        input(420, doors, {doors ? EventType::doors_on : EventType::doors_off});
    }
    checkPanel(run, source, events, frame, true, false, 0);
    if (pair) {
        input(610, false, {EventType::doors_off, EventType::speed_on});
    } else {
        input(420, false, {EventType::doors_off});
        checkPanel(run, source, events, frame, false, false, 0);
        input(420, true, {EventType::doors_on});
    }
    checkPanel(run, source, events, frame, !pair, pair, 1);
    // Keep the connection live without generating any additional transition.
    input(pair ? 610 : 420, !pair, {});
    CHECK(taken == 1 && commits == int(!busy) && saved == int(!busy));
    resume.release();
    if (refill) {
        CHECK(paused.tryAcquire(1, 10000));
        CHECK(taken == 2 && waiting == 255 && commits == 1 && saved == 1);
    } else {
        drain(257 - int(rollback));
        checkDisk(file, events, rollback, 256);
        checkPanel(run, source, events, frame, !pair, pair, 1 + int(rollback));
    }
    input(pair ? 590 : 420, false, {pair ? EventType::speed_off : EventType::doors_off});
    if (refill) {
        CHECK(taken == 2 && commits == 1);
        resume.release();
    }
    drain(258 - int(rollback));
    const int losses = 1 + int(rollback);
    checkPanel(run, source, events, frame, false, false, losses);
    run.window().close();
    until([&] { return run.window().finalStatusShown(); });
    CHECK(visible(run.window().scene().rootObject(), "shutdownUnsaved")
          == QStringLiteral("Несохранённых событий: %1").arg(losses));
    run.window().close();
    until([&] { return !run.window().isVisible(); });
    CHECK(events.size() == 259 && taken == 258 && inserts == 258 && saved + losses == 259);
    checkDisk(file, events, rollback, 258);
    std::printf("PASS queue %s rows=%d unsaved=%d\n", name, saved, losses);
}

} // namespace

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    app.setQuitOnLastWindowClosed(false);
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    CHECK(argc == 2);
    QTemporaryDir directory;
    CHECK(directory.isValid());
    exercise(argv[1], directory.filePath(QStringLiteral("queue.db")));
}
