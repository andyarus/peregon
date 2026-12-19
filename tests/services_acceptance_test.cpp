#include "panel_run.hpp"
#include "event_card.hpp"

#include <QDateTime>
#include <QDeadlineTimer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkProxy>
#include <QProcess>
#include <QQuickItem>
#include <QSemaphore>
#include <QSGRendererInterface>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QTimeZone>
#include <QTimer>
#include <QUdpSocket>
#include <QUuid>
#include <QtEndian>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <source_location>
#include <utility>
#include <vector>

namespace {
using namespace peregon;
using namespace std::chrono_literals;

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "services_acceptance_test.cpp:%d: %s\n", __LINE__, #expr); \
    std::exit(EXIT_FAILURE); \
} } while (false)

void until(auto done, int ms = 5000, std::source_location site = std::source_location::current())
{
    QDeadlineTimer deadline(ms);
    while (!done() && !deadline.hasExpired())
        QTest::qWait(1);
    if (!done()) {
        std::fprintf(stderr, "Timeout at line %u in %s\n", unsigned(site.line()), site.function_name());
        std::exit(EXIT_FAILURE);
    }
}

void sendFrame(QUdpSocket &socket, quint16 port, unsigned session, unsigned frame,
               unsigned speed, bool doors)
{
    QByteArray bytes = QByteArray::fromHex("504701000000002a0000003cffe701e00c1c03520001d022");
    bytes[3] = doors ? 1 : 0;
    qToBigEndian(quint32(frame), bytes.data() + 4);
    qToBigEndian(quint16(speed), bytes.data() + 8);
    qToBigEndian(quint16(session), bytes.data() + 20);
    quint16 crc = 0xffff;
    for (int i = 0; i < 22; ++i) {
        crc ^= quint8(bytes[i]) << 8;
        for (int bit = 0; bit < 8; ++bit)
            crc = quint16((crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0));
    }
    qToBigEndian(crc, bytes.data() + 22);
    CHECK(socket.writeDatagram(bytes, QHostAddress::LocalHost, port) == bytes.size());
}

const QByteArray partial = "GET /api/v1/status HTTP/1.1\r\nHost: localhost\r\n";
const QByteArray get = partial + "\r\n";

void request(QTcpSocket &socket, quint16 port, const QByteArray &message)
{
    socket.setProxy(QNetworkProxy{QNetworkProxy::NoProxy});
    socket.connectToHost(QHostAddress::LocalHost, port);
    CHECK(socket.write(message) == message.size());
}

QByteArray finish(QTcpSocket &socket)
{
    until([&] { return socket.state() == QAbstractSocket::UnconnectedState; });
    return socket.bytesAvailable() ? socket.readAll() : QByteArray{};
}

QJsonObject body(QTcpSocket &socket)
{
    const auto response = finish(socket);
    const auto end = response.indexOf("\r\n\r\n");
    CHECK(end > 0 && response.startsWith("HTTP/1.1 200 OK\r\n"));
    CHECK(response.contains("\r\nContent-Type: application/json\r\n"));
    const auto json = QJsonDocument::fromJson(response.mid(end + 4));
    CHECK(json.isObject());
    return json.object();
}

QQuickItem *findItem(QQuickItem *root, const QString &name)
{
    if (root->objectName() == name)
        return root;
    for (auto *child : root->childItems())
        if (auto *item = findItem(child, name))
            return item;
    return nullptr;
}

struct Fixture {
    InputTime now{};
    TripSnapshot shown{};
    InputStats stats{};
    PanelSourceStatus source{};
    std::vector<Event> events, saved;
    std::atomic<quint64> publications{}, reads{}, acquiredAfter{};
    quint64 shownPublication{};
    QUdpSocket sender;
    unsigned session;
    PanelRun run;

    Fixture(const QString &file, unsigned id = 1, quint16 port = 0, WriteObserver observer = {})
        : session(id), run(quint16(id), RunId{quint8(id)}, file, port, std::move(observer),
                           [this] { return now; }, 0)
    {
        // Record both accesses inside the server's snapshot lock. Associate
        // each panel revision with the actual publication count, not its ID.
        run.onAccess([this](bool publish) {
            if (publish)
                ++publications;
            else {
                acquiredAfter = publications.load();
                ++reads;
            }
        });
        run.onWrite([this](const Event &event, bool acknowledged) {
            (acknowledged ? saved : events).push_back(event);
        });
        run.window().presentedState = [this](const TripSnapshot &trip, const InputStats &input,
                                            const PanelSourceStatus &status) {
            shown = trip;
            stats = input;
            source = status;
            shownPublication = publications.load();
        };
    }

    QQuickItem *item(const QString &name)
    {
        auto *p = findItem(run.window().scene().rootObject(), name);
        CHECK(p && p->isVisible());
        return p;
    }

    QString text(const QString &name) { return item(name)->property("text").toString(); }

    void transfer()
    {
        auto &window = run.window();
        const auto before = window.transfers();
        window.requestUpdate();
        until([&] { return window.transfers() > before; });
    }

    void start(bool conflict = false)
    {
        run.start();
        until([&] { return run.window().transfers() > 0; });
        CHECK(run.httpPort() && bool(run.port()) == !conflict && source.open == !conflict);
        auto *button = item("screenButton");
        QTest::mouseClick(&run.window(), Qt::LeftButton, Qt::NoModifier,
                          button->mapToScene(button->boundingRect().center()).toPoint());
        transfer();
        CHECK(!shown.frame_number && !shown.accepted_frames && events.empty());
        CHECK(run.window().scene().property("journalCards").toList().isEmpty());
    }

    void send(int number, int speed, bool doors = false)
    {
        now += 100ms;
        const auto count = shown.accepted_frames;
        sendFrame(sender, run.port(), session, number, speed, doors);
        until([&] { return shown.accepted_frames == count + 1; });
        CHECK(shown.frame_number == unsigned(number) && shown.speed_tenths_kmh == unsigned(speed));
        CHECK(shown.doors_open == doors && shown.age == 0ms && stats.last_accepted == now);
    }

    void close()
    {
        run.window().close();
        if (source.storage.unsaved) {
            until([&] { return run.window().finalStatusShown(); });
            run.window().close();
        }
        until([&] { return !run.window().isVisible(); });
        CHECK(run.httpServer()->isFinished());
    }

    // Build an independent oracle from the sent packets, including all zero counters.
    // Speeds are at or below the clearing threshold, or above the limit.
    QJsonObject expected(int count, int frame, int speed, bool doors = false, int age = 0,
                         int unsaved = 0, bool conflict = false, bool unavailable = false)
    {
        const bool lost = age >= 1500;
        const bool live = count && !lost;
        const auto alarm = [lost](bool on) {
            return !on ? Alarm::inactive : lost ? Alarm::unconfirmed : Alarm::active;
        };
        TripSnapshot trip{};
        trip.session = quint16(session);
        trip.accepted_frames = count;
        trip.connection = lost ? Connection::lost : live ? Connection::live : Connection::waiting;
        trip.speed_alarm = alarm(speed > 600);
        trip.doors_alarm = alarm(doors && speed > 0);
        QJsonValue readings(QJsonValue::Null);
        if (count) {
            trip.frame_number = frame;
            trip.age = std::chrono::milliseconds{age};
        }
        if (live) {
            trip.speed_tenths_kmh = speed;
            trip.speed_limit_kmh = 60;
            trip.effort_percent = -25;
            trip.pressure_kpa = 480;
            trip.voltage_v = 3100;
            trip.distance_m = 850;
            trip.doors_open = doors;
            readings = QJsonObject{{"speed_tenths_kmh", speed}, {"speed_limit_kmh", 60},
                {"effort_percent", -25}, {"pressure_kpa", 480}, {"voltage_v", 3100},
                {"distance_m", 850}, {"doors_open", doors}};
        }
        InputStats input{};
        if (count)
            input.last_accepted = now - std::chrono::milliseconds{age};
        CHECK(shown == trip && stats == input && source.open == !conflict);
        CHECK(source.storage.unsaved == unsigned(unsaved));
        const auto name = [](Alarm a) {
            return QString::fromLatin1(a == Alarm::inactive ? "inactive"
                                       : a == Alarm::active ? "active" : "unconfirmed");
        };
        const auto null = QJsonValue(QJsonValue::Null);
        const QJsonObject rejected{{"length", 0}, {"signature", 0}, {"version", 0}, {"flags", 0},
            {"crc", 0}, {"range", 0}, {"session", 0}, {"duplicate", 0}, {"old_or_ambiguous", 0}};
        return {{"revision", qint64(source.revision)}, {"session", int(session)},
            {"frame", count ? QJsonValue(frame) : null}, {"age_ms", count ? QJsonValue(age) : null},
            {"connection", QString::fromLatin1(conflict ? "input_error" : lost ? "lost" : live ? "live" : "waiting")},
            {"readings", readings}, {"accepted_frames", count}, {"rejected", rejected},
            {"alarms", QJsonObject{{"doors", name(trip.doors_alarm)}, {"speed", name(trip.speed_alarm)}}},
            {"discarded_after_pause", 0}, {"discarded_after_error", 0}, {"source_errors", 0},
            {"input_fault", false}, {"unsaved_events", unsaved},
            {"sqlite", QString::fromLatin1(unavailable ? "unavailable" : unsaved ? "degraded" : "ready")}};
    }

    void check(const QJsonObject &expected)
    {
        transfer();
        const auto cards = run.window().scene().property("journalCards");
        const auto eventsBefore = events.size();
        const auto revision = expected.value("revision").toInteger(-1);
        CHECK(text("diagnosticsTitle") == QStringLiteral("Текущий запуск · ревизия %1").arg(revision));
        const auto connection = expected.value("connection").toString();
        CHECK(text("frame") == (shown.frame_number ? QString::number(*shown.frame_number)
                                                   : QStringLiteral("—")));
        for (const auto key : {"doors", "speed"}) {
            const auto state = expected.value("alarms").toObject().value(key).toString();
            const auto label = text(QString::fromLatin1(key) + "Alarm");
            CHECK(label.startsWith(state == "inactive" ? "✓" : "!"));
            CHECK(label.endsWith("не подтверждено") == (state == "unconfirmed"));
        }
        CHECK(text("status") == (connection == "live" ? "На связи" : connection == "lost"
            ? "Нет связи" : connection == "input_error" ? "Ошибка приёма" : "Ожидание данных"));
        const auto speed = expected.value("readings").toObject().value("speed_tenths_kmh").toInt(-1);
        CHECK(text("speed") == (speed < 0 ? QStringLiteral("—")
            : QStringLiteral("%1,%2").arg(speed / 10).arg(speed % 10)));
        CHECK(text("serviceНесохранено") == QStringLiteral("Несохранено: %1").arg(source.storage.unsaved));
        CHECK(text("doors") == (speed < 0 ? "—" : *shown.doors_open ? "Открыты" : "Закрыты"));
        CHECK(text("pressure") == (speed < 0 ? "—  кПа" : "480  кПа"));
        CHECK(text("voltage") == (speed < 0 ? "—  В" : "3100  В"));
        CHECK(text("distance") == (speed < 0 ? "—  м" : "850  м"));
        CHECK(text("effort") == (speed < 0 ? "—" : "Торможение 25 %"));
        const auto before = reads.load();
        QTcpSocket client;
        request(client, run.httpPort(), get);
        CHECK(body(client) == expected);
        CHECK(reads == before + 1 && shownPublication && acquiredAfter == shownPublication);
        CHECK(qint64(source.revision) == revision && events.size() == eventsBefore);
        CHECK(run.window().scene().property("journalCards") == cards);
    }
};

// T-12. A second client connects after publication while the first handler
// still owns its old snapshot. No clock changes while a checkpoint is read.
void states(const QString &file)
{
    QSemaphore acquired, resume;
    std::atomic<bool> pause{};
    Fixture f(file);
    const auto *server = f.run.httpServer();
    QObject::connect(server, &StatusServer::snapshotAcquired, server, [&] {
        if (pause.exchange(false)) {
            acquired.release();
            CHECK(resume.tryAcquire(1, 10000));
        }
    }, Qt::DirectConnection);
    f.start();
    f.check(f.expected(0, 0, 0));
    f.send(41, 420);
    const auto ordinary = f.expected(1, 41, 420);
    f.check(ordinary);
    QTcpSocket first, second;
    pause = true;
    request(first, f.run.httpPort(), get);
    until([&] { return acquired.available() == 1; });
    CHECK(f.acquiredAfter == f.shownPublication);
    f.send(42, 610, true);
    const auto alarms = f.expected(2, 42, 610, true);
    CHECK(alarms.value("revision").toInteger() > ordinary.value("revision").toInteger());
    request(second, f.run.httpPort(), get);
    until([&] { return second.state() == QAbstractSocket::ConnectedState && !second.bytesToWrite(); });
    resume.release();
    CHECK(body(first) == ordinary && body(second) == alarms);
    CHECK(f.acquiredAfter == f.shownPublication);
    f.check(alarms);
    until([&] { return f.saved.size() == 3; });
    f.now += 1000ms;
    until([&] { return f.shown.age == 1000ms; });
    f.now += 500ms;
    until([&] { return f.shown.connection == Connection::lost; });
    const auto lost = f.expected(2, 42, 610, true, 1500);
    f.check(lost);
    CHECK(f.events.size() == 4 && f.events.back().type == EventType::lost);
    const auto before = f.run.window().scene().property("journalCards");
    const auto readCount = f.reads.load();
    QTcpSocket post, missing;
    request(post, f.run.httpPort(), "POST /api/v1/status HTTP/1.1\r\nHost: localhost\r\n\r\n");
    CHECK(finish(post).startsWith("HTTP/1.1 405 "));
    request(missing, f.run.httpPort(), "GET /history HTTP/1.0\r\n\r\n");
    CHECK(finish(missing).startsWith("HTTP/1.1 404 "));
    CHECK(f.reads == readCount && f.events.size() == 4);
    CHECK(f.run.window().scene().property("journalCards") == before);
    f.check(lost);
    f.send(43, 590);
    f.check(f.expected(3, 43, 590));
    CHECK(f.events.size() == 7 && f.events[4].type == EventType::restored
          && f.events[5].type == EventType::doors_off && f.events[6].type == EventType::speed_off);
    f.close();

    QUdpSocket occupied;
    CHECK(occupied.bind(QHostAddress::LocalHost, 0, QUdpSocket::DontShareAddress));
    Fixture blocked(file, 2, occupied.localPort());
    blocked.start(true);
    blocked.check(blocked.expected(0, 0, 0, false, 0, 0, true));
    blocked.close();
}

void capacity(const QString &file)
{
    int active = 0, partials = 0;
    Fixture f(file);
    const auto *server = f.run.httpServer();
    QObject::connect(server, &StatusServer::clientsChanged, &f.run.window(), [&](int count) {
        CHECK(count >= 0 && count <= 8);
        active = count;
    });
    QObject::connect(server, &StatusServer::partialRequest, &f.run.window(), [&] { ++partials; });
    f.start();
    f.send(1, 420);
    until([&] { return f.saved.size() == 1; });
    std::array<QTcpSocket, 8> sockets;
    const auto port = f.run.httpPort();
    const auto held = [&](int first) {
        CHECK(active == 8 - first && partials == 8);
        for (int i = first; i < 8; ++i)
            CHECK(sockets[i].state() == QAbstractSocket::ConnectedState
                  && !sockets[i].bytesToWrite() && !sockets[i].bytesAvailable());
    };
    for (auto &client : sockets)
        request(client, port, partial);
    until([&] { return active == 8 && partials == 8; });
    held(0);
    f.send(2, 430);
    held(0);
    bool connected = false;
    QTcpSocket ninth;
    QObject::connect(&ninth, &QTcpSocket::connected, &ninth, [&] { connected = true; });
    request(ninth, port, get);
    CHECK(finish(ninth).isEmpty() && connected);
    held(0);
    f.send(3, 440);
    held(0);
    sockets[0].abort();
    until([&] { return active == 7; });
    f.send(4, 450);
    held(1);
    f.check(f.expected(4, 4, 450));
    until([&] { return active == 7; });
    f.send(5, 460);
    held(1);
    f.check(f.expected(5, 5, 460));
    for (int i = 1; i < 7; ++i)
        sockets[i].abort();
    until([&] { return active == 1; });
    held(7);
    std::puts("http held=8 ninth=refused replacement=200 udp_accepted=5");
    CHECK(f.events.size() == 1 && f.saved.size() == 1);
    QDeadlineTimer deadline(10000);
    f.close();
    until([&] { return !active && sockets.back().state() == QAbstractSocket::UnconnectedState; });
    CHECK(!deadline.hasExpired() && !sockets.back().bytesAvailable());
}

// Verify the file exists before opening an independent QSQLITE connection.
struct Database {
    QString name = QUuid::createUuid().toString();
    QSqlDatabase db = QSqlDatabase::addDatabase("QSQLITE", name);

    explicit Database(const QString &file)
    {
        CHECK(QFileInfo::exists(file));
        db.setDatabaseName(file);
        CHECK(db.open());
    }
    ~Database()
    {
        db.close();
        db = QSqlDatabase{};
        QSqlDatabase::removeDatabase(name);
    }
    void exec(const QString &sql)
    {
        QSqlQuery query(db);
        if (!query.exec(sql)) {
            std::fprintf(stderr, "SQLite: %s\n", qPrintable(query.lastError().text()));
            std::exit(EXIT_FAILURE);
        }
    }
};

struct Row {
    int id;
    QByteArray run;
    QString sequence;
    int session;
    qint64 utc;
    int frame, kind, speed, limit, doors;
    bool operator==(const Row &) const = default;
};

qint64 utcMs(const Event &event)
{
    return std::chrono::floor<std::chrono::milliseconds>(event.utc.time_since_epoch()).count();
}

Row row(int id, int run, int sequence, qint64 utc, int frame, int kind, int speed, int doors = 0)
{
    QByteArray key(16, 0);
    key[0] = char(run);
    return {id, key, QString::number(sequence), run, utc, frame, kind, speed, 60, doors};
}

// Independent SQL projection, including the NULL fields of every frame event.
void checkDatabase(const QString &file, const std::vector<Row> &expected)
{
    Database reader(file);
    QSqlQuery q(reader.db);
    CHECK(q.exec("PRAGMA quick_check") && q.next() && q.value(0).toString() == "ok" && !q.next());
    CHECK(q.exec("SELECT id,run,sequence,session,utc_ms,frame,kind,speed,speed_limit,doors,"
                 "age,threshold FROM events ORDER BY id"));
    for (const auto &r : expected) {
        CHECK(q.next());
        for (int i = 0; i < 12; ++i)
            CHECK(q.isNull(i) == (i >= 10));
        const Row actual{q.value(0).toInt(), q.value(1).toByteArray(), q.value(2).toString(),
                         q.value(3).toInt(), q.value(4).toLongLong(), q.value(5).toInt(),
                         q.value(6).toInt(), q.value(7).toInt(), q.value(8).toInt(), q.value(9).toInt()};
        CHECK(actual == r);
    }
    CHECK(!q.next() && !q.lastError().isValid());
}

void externalLock(const QString &file)
{
    std::atomic<qint64> started{}, replied{};
    const auto tick = [] {
        return std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    // The product opens its connection with QSQLITE_BUSY_TIMEOUT=250.
    std::printf("external lock: busy_timeout_ms=250 observer_limit_ms=5000\n");
    std::fflush(stdout);
    Fixture f(file);
    f.run.observeQueue({{}, [&](const Event &e, std::size_t depth) {
        if (e.sequence == 2) {
            CHECK(depth == 0);
            started = tick();
        }
    }, [&](const Event &e) {
        if (e.sequence == 2)
            replied = tick();
    }});
    f.start();
    f.send(1, 550);
    until([&] { return f.saved.size() == 1; });
    Database lock(file);
    lock.exec("BEGIN IMMEDIATE");
    f.send(2, 610);
    until([&] { return started.load() != 0; });
    until([&] { return tick() - started.load() >= 20000; });
    CHECK(!replied.load() && !f.source.storage.unsaved);
    f.send(3, 620);
    f.transfer();
    CHECK(f.text("speed") == "62,0" && !replied.load());
    const auto update = tick();
    f.send(4, 630);
    until([&] { return replied.load() && f.source.storage.unsaved == 1; });
    const auto elapsed = replied.load() - started.load();
    CHECK(started.load() < update && update < replied.load() && elapsed >= 200000 && elapsed < 5000000);
    std::printf("locked,worker_us=%lld,display_us=%lld\n", static_cast<long long>(elapsed),
                static_cast<long long>(update - started.load()));
    CHECK(f.source.storage.sqliteStatus.contains("Ошибка записи"));
    CHECK(f.source.storage.sqliteStatus.contains("locked", Qt::CaseInsensitive));
    CHECK(f.text("serviceSQLite").contains("Ошибка записи"));
    CHECK(f.saved.size() == 1 && f.events.size() == 2);
    f.check(f.expected(4, 4, 630, false, 0, 1));
    lock.exec("ROLLBACK");
    f.send(5, 590);
    until([&] { return f.saved.size() == 2; });
    f.check(f.expected(5, 5, 590, false, 0, 1));
    CHECK(f.text("storageWarning") == "Не сохранено событий · 1");
    CHECK(f.events.size() == 3 && f.events[1].type == EventType::speed_on
          && f.events[2].type == EventType::speed_off && f.saved[1].sequence == 3);
    f.close();
    checkDatabase(file, {row(1, 1, 1, utcMs(f.events[0]), 1, 0, 550),
                         row(2, 1, 3, utcMs(f.events[2]), 5, 6, 590)});
    Fixture clean(file, 2);
    clean.start();
    clean.check(clean.expected(0, 0, 0));
    clean.close();
}

void unavailable(const QString &file)
{
    CHECK(QDir().mkdir(file));
    {
        Fixture f(file);
        f.start();
        CHECK(f.source.storage.sqliteStatus.contains("Ошибка открытия"));
        f.check(f.expected(0, 0, 0, false, 0, 0, false, true));
        f.send(1, 550);
        f.send(2, 610);
        f.send(3, 590);
        f.check(f.expected(3, 3, 590, false, 0, 3, false, true));
        CHECK(f.saved.empty() && f.events.empty());
        CHECK(f.text("diagnosticEvent0") == "#3 Скорость в норме");
        CHECK(f.text("diagnosticEvent1") == "#2 Превышение скорости");
        CHECK(f.text("diagnosticEvent2") == "#1 Подключение");
        f.close();
    }
    CHECK(QDir().rmdir(file));
    Fixture next(file, 2);
    next.start();
    next.send(1, 550);
    next.send(2, 610);
    next.send(3, 590);
    until([&] { return next.saved.size() == 3; });
    next.check(next.expected(3, 3, 590));
    next.close();
    checkDatabase(file, {row(1, 2, 1, utcMs(next.saved[0]), 1, 0, 550),
                         row(2, 2, 2, utcMs(next.saved[1]), 2, 5, 610),
                         row(3, 2, 3, utcMs(next.saved[2]), 3, 6, 590)});
}

// T-11. Seed 9,999 rows, leaving the final slot for the real child's connection.
void seed(const QString &file)
{
    {
        HistoryStore schema;
        CHECK(schema.open(file).isEmpty());
    }
    Database data(file);
    data.exec(R"sql(
        WITH RECURSIVE n(x) AS (VALUES(1) UNION ALL SELECT x+1 FROM n WHERE x<9999)
        INSERT INTO events(run,sequence,session,utc_ms,frame,kind,speed,speed_limit,doors)
        SELECT X'09000000000000000000000000000000',CAST(x AS TEXT),9,x,x,
               CASE WHEN x=1 THEN 0 WHEN x%2=0 THEN 3 ELSE 4 END,420,60,1-(x%2)
          FROM n ORDER BY x
    )sql");
}

std::vector<Row> expectedSeed()
{
    std::vector<Row> expected;
    for (int n = 1; n < 10000; ++n)
        expected.push_back(row(n, 9, n, n, n, n == 1 ? 0 : n % 2 ? 4 : 3, 420, n % 2 == 0));
    return expected;
}

// In addition to the independent SQL pass, check the application's read path
// down to the empty page, including the first and last cards of every page.
void checkPages(const QString &file, const std::vector<Row> &expected)
{
    HistoryStore store;
    CHECK(store.open(file).isEmpty() && expected.size() == 10000);
    std::optional<std::int64_t> before;
    auto it = expected.rbegin();
    for (unsigned page = 1; page <= 201; ++page) {
        const auto result = store.read({1, page, before});
        CHECK(result.error.empty() && result.rows.size() == (page == 201 ? 0u : 50u));
        for (const auto &entry : result.rows) {
            CHECK(it != expected.rend());
            const auto &r = *it++;
            const auto &event = entry.event;
            CHECK(entry.id == r.id && QString::number(event.sequence) == r.sequence);
            CHECK(event.session == r.session && utcMs(event) == r.utc);
            CHECK(event.frame_number == unsigned(r.frame) && int(event.type) == r.kind);
            CHECK(QByteArray(reinterpret_cast<const char *>(event.run_id.data()), 16) == r.run);
            const auto *facts = std::get_if<FrameFacts>(&event.facts);
            CHECK(facts && facts->speed_tenths_kmh == r.speed && facts->speed_limit_kmh == r.limit
                  && int(facts->doors_open) == r.doors);
            if (&entry == &result.rows.front() || &entry == &result.rows.back()) {
                const auto card = eventCard(event);
                const auto key = QUuid::fromRfc4122(r.run).toString(QUuid::WithoutBraces) + "/" + r.sequence;
                CHECK(card.value("key").toString() == key);
                CHECK(card.value("frame").toString() == QString::number(r.frame));
                CHECK(card.value("session").toString() == QString::number(r.session));
                CHECK(card.value("utc").toString()
                      == QDateTime::fromMSecsSinceEpoch(r.utc, QTimeZone::UTC).toString(Qt::ISODateWithMs));
                CHECK(card.value("title").toString() == (r.kind == 0 ? "Подключение"
                    : r.kind == 3 ? "Двери открыты в движении" : r.kind == 4 ? "Тревога дверей снята"
                    : "Превышение скорости"));
                const auto details = QStringLiteral("Скорость %1,0 км/ч · лимит 60 км/ч · двери %2")
                    .arg(r.speed / 10).arg(r.doors ? "открыты" : "закрыты");
                CHECK(card.value("facts").toString() == details);
            }
            before = entry.id;
        }
    }
    CHECK(it == expected.rend());
}

int childPanel(WriteStep stop, const QString &token)
{
    // Run only in a fresh directory prepared for this child. Never open
    // an existing database, even when the executable is invoked by hand.
    if (QUuid(token).isNull() || QUuid(token).toString(QUuid::WithoutBraces) != token
        || QDir::current().dirName() != token || !QDir::current().isEmpty())
        return 2;
    const auto childFile = QStringLiteral("panel.sqlite");
    QFile output(childFile);
    if (!output.open(QIODevice::WriteOnly | QIODevice::NewOnly))
        return 2;
    output.close();
    seed(childFile);
    int current = 0;
    Fixture f(childFile, 1, 0, [&](WriteStep step) {
        if (current == 2) {
            std::printf("STEP %d\n", int(step));
            std::fflush(stdout);
            if (step == stop) {
                // The parent holds the pipe open without writing. Never return
                // to SQLite or enqueue a reply from this observation point.
                std::getchar();
                std::_Exit(EXIT_FAILURE);
            }
        }
        return true;
    });
    f.run.observeQueue({{}, [&](const Event &event, std::size_t depth) {
        CHECK(depth == 0 && event.sequence == unsigned(++current));
        if (current == 2) {
            CHECK(event.type == EventType::speed_on && event.frame_number == 42);
            std::printf("TAKEN %lld\n", static_cast<long long>(utcMs(event)));
            std::fflush(stdout);
        }
    }, [](const Event &posted) { CHECK(posted.sequence == 1); }});
    f.start();
    f.send(41, 420);
    until([&] { return f.saved.size() == 1; });
    CHECK(f.events.size() == 1 && f.saved[0].type == EventType::connected);
    std::printf("READY %u %lld\n", unsigned(f.run.port()), static_cast<long long>(utcMs(f.saved[0])));
    std::fflush(stdout);
    QTimer::singleShot(30000, [] { std::_Exit(EXIT_FAILURE); });
    return QCoreApplication::exec();
}

QByteArray line(QProcess &child)
{
    QDeadlineTimer deadline(10000);
    while (!child.canReadLine()) {
        CHECK(!deadline.hasExpired());
        CHECK(child.waitForReadyRead(1000) || child.state() == QProcess::Running);
    }
    const auto value = child.readLine().trimmed();
    std::printf("child %lld: %s\n", static_cast<long long>(child.processId()), value.constData());
    return value;
}

void interrupt(WriteStep stop)
{
    QTemporaryDir directory;
    CHECK(directory.isValid());
    const auto token = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto work = directory.filePath(token);
    CHECK(QDir().mkdir(work));
    const auto file = QDir(work).filePath("panel.sqlite");
    auto expected = expectedSeed();
    QProcess child;
    child.setWorkingDirectory(work);
    child.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    const QStringList args{"--child", QString::number(int(stop)), token};
    if (stop == WriteStep::inserted) {
        QFile sentinel(file);
        CHECK(sentinel.open(QIODevice::WriteOnly | QIODevice::NewOnly));
        CHECK(sentinel.write("keep") == 4);
        sentinel.close();
        child.start(QCoreApplication::applicationFilePath(), args);
        CHECK(child.waitForFinished(10000) && child.exitStatus() == QProcess::NormalExit && child.exitCode() == 2);
        CHECK(sentinel.open(QIODevice::ReadOnly) && sentinel.readAll() == "keep");
        sentinel.close();
        CHECK(sentinel.remove());
    }
    child.start(QCoreApplication::applicationFilePath(), args);
    CHECK(child.waitForStarted(10000));
    const auto ready = line(child).split(' ');
    CHECK(ready.size() == 3 && ready[0] == "READY" && ready[1].toUShort());
    expected.push_back(row(10000, 1, 1, ready[2].toLongLong(), 41, 0, 420));
    checkDatabase(file, expected);
    QUdpSocket sender;
    sendFrame(sender, ready[1].toUShort(), 1, 42, 610, false);
    const auto taken = line(child).split(' ');
    CHECK(taken.size() == 2 && taken[0] == "TAKEN" && taken[1].toLongLong() > 0);
    for (const auto step : {WriteStep::inserted, WriteStep::evicted, WriteStep::committed}) {
        CHECK(line(child) == "STEP " + QByteArray::number(int(step)));
        if (step == stop)
            break;
    }
    CHECK(child.state() == QProcess::Running);
    child.kill();
    CHECK(child.waitForFinished(10000) && child.readAllStandardOutput().isEmpty());
    CHECK(child.exitStatus() == QProcess::CrashExit);
    CHECK(QFileInfo::exists(file));
    if (stop == WriteStep::committed) {
        expected.erase(expected.begin());
        expected.push_back(row(10001, 1, 2, taken[1].toLongLong(), 42, 5, 610));
    }
    // Reopen the original path with all SQLite sidecars untouched.
    Fixture restart(file, 2);
    restart.start();
    restart.check(restart.expected(0, 0, 0));
    checkDatabase(file, expected);
    checkPages(file, expected);
    restart.send(1, 550);
    until([&] { return restart.saved.size() == 1; });
    CHECK(restart.events.size() == 1 && restart.saved[0].type == EventType::connected);
    expected.erase(expected.begin());
    expected.push_back(row(expected.back().id + 1, 2, 1, utcMs(restart.saved[0]), 1, 0, 550));
    checkDatabase(file, expected);
    checkPages(file, expected);
    restart.close();
    std::printf("interrupted step=%d before=10000 after=10000 newest=%d\n", int(stop), expected.back().id);
}
} // namespace

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    app.setQuitOnLastWindowClosed(false);
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    const auto args = app.arguments();
    if (args.size() == 4 && args[1] == "--child") {
        bool ok = false;
        const int step = args[2].toInt(&ok);
        CHECK(ok && step >= int(WriteStep::inserted) && step <= int(WriteStep::committed));
        return childPanel(WriteStep(step), args[3]);
    }
    CHECK(args.size() == 1);
    QTemporaryDir directory;
    CHECK(directory.isValid());
    states(directory.filePath("status.db"));
    capacity(directory.filePath("capacity.db"));
    externalLock(directory.filePath("locked.db"));
    unavailable(directory.filePath("unavailable.db"));
    for (const auto step : {WriteStep::inserted, WriteStep::evicted, WriteStep::committed})
        interrupt(step);
    std::puts("PASS panel.services");
}
