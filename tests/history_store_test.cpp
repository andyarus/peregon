#include "event_card.hpp"
#include "history_store.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QMap>
#include <QProcess>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QUuid>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <vector>

namespace {
using namespace peregon;
using namespace std::chrono_literals;
using enum EventType;
using enum WriteStep;

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "history_store_test.cpp:%d: %s\n", __LINE__, #condition); \
    std::exit(EXIT_FAILURE); \
} } while (false)

constexpr RunId run{1, 0, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 255};

Event sample(unsigned n)
{
    return {run, n, 65535, UtcTime{24h + 123ms}, n, connected, FrameFacts{420, 60, false}};
}

HistoryPage readPage(HistoryStore &store, std::uint64_t number,
                     std::optional<std::int64_t> before = {})
{
    const HistoryRequest request{42, number, before};
    auto page = store.read(request);
    CHECK(page.request == request && page.error.empty());
    return page;
}

void restart(const QString &file)
{
    std::vector<Event> events;
    for (const auto type : {connected, lost, restored, doors_on, speed_on, doors_off, speed_off}) {
        auto e = sample(static_cast<unsigned>(events.size() + 1));
        e.type = type;
        e.frame_number = UINT32_MAX;
        if (type == lost)
            e.facts = LossFacts{1505ms, 1500ms};
        if (type == doors_on || type == speed_on)
            e.facts = FrameFacts{1600, 1, true};
        events.push_back(e);
    }
    events[1].utc = UtcTime::min();
    events[2].utc = UtcTime::min() + 1ms;
    events[3].utc = UtcTime::max();
    events.back().sequence = UINT64_MAX;
    auto other = events.front();
    other.run_id.back() = 42;
    other.facts = FrameFacts{590, 60, false};
    events.push_back(other);
    {
        HistoryStore store;
        CHECK(store.open(file).isEmpty() && readPage(store, 1).rows.empty());
        for (const auto &e : events)
            CHECK(store.append(e).isEmpty());
        auto duplicate = events.front();
        duplicate.frame_number = 7;
        CHECK(!store.append(duplicate).isEmpty());
    }
    HistoryStore store;
    CHECK(store.open(file).isEmpty());
    const auto page = readPage(store, 1);
    CHECK(page.rows.size() == events.size());
    for (std::size_t i = 0; i < events.size(); ++i) {
        const auto &expected = events[events.size() - 1 - i];
        CHECK(page.rows[i].event.type == expected.type);
        CHECK(eventCard(page.rows[i].event) == eventCard(expected));
    }
}

void external(const QString &file, auto action)
{
    const auto name = QStringLiteral("test-connection");
    {
        auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        db.setDatabaseName(file);
        CHECK(db.open());
        QSqlQuery query(db);
        action(query);
    }
    QSqlDatabase::removeDatabase(name);
}

// Populate a private file in a single statement, using the production schema.
void seed(const QString &file, int count)
{
    HistoryStore store;
    CHECK(store.open(file).isEmpty() && store.append(sample(1)).isEmpty());
    external(file, [&](QSqlQuery &q) {
        CHECK(q.exec(QStringLiteral(
            "WITH RECURSIVE ids(n) AS (VALUES(2) UNION ALL SELECT n+1 FROM ids WHERE n<%1) "
            "INSERT INTO events(run,sequence,session,utc_ms,frame,kind,speed,speed_limit,doors,age,threshold) "
            "SELECT run,CAST(n AS TEXT),session,utc_ms,n,kind,speed,speed_limit,doors,age,threshold "
            "FROM events,ids WHERE id=1 ORDER BY n").arg(count)));
    });
}

void range(const HistoryPage &page, int newest, int oldest)
{
    CHECK(page.rows.size() == static_cast<std::size_t>(newest - oldest + 1));
    for (const auto &row : page.rows)
        CHECK(row.id == newest--);
}

void pagination(const QString &file, unsigned additions)
{
    seed(file, 120);
    HistoryStore store;
    CHECK(store.open(file).isEmpty());
    const auto first = readPage(store, 1);
    range(first, 120, 71);
    for (unsigned i = 1; i <= additions; ++i)
        CHECK(store.append(sample(120 + i)).isEmpty());
    const auto second = readPage(store, 2, first.rows.back().id);
    range(second, 70, 21);
    range(readPage(store, 3, second.rows.back().id), 20, 1);
    range(readPage(store, 4), 120 + additions, 71 + additions);
}

void failures(const QString &file)
{
    seed(file, 50);
    HistoryStore store;
    CHECK(store.open(file).isEmpty());
    range(readPage(store, 1), 50, 1);
    CHECK(readPage(store, 2, 1).rows.empty());
    external(file, [&](QSqlQuery &q) {
        CHECK(q.exec(QStringLiteral("BEGIN IMMEDIATE")));
        CHECK(!store.append(sample(51)).isEmpty());
        CHECK(q.exec(QStringLiteral("ROLLBACK")));
        CHECK(q.exec(QStringLiteral("ALTER TABLE events RENAME TO offline")));
        const HistoryRequest request{42, 3, 51};
        const auto failed = store.read(request);
        CHECK(failed.request == request && !failed.error.empty() && failed.rows.empty());
        CHECK(q.exec(QStringLiteral("ALTER TABLE offline RENAME TO events")));
    });
    range(readPage(store, 4, 51), 50, 1);
    external(file, [&](QSqlQuery &q) {
        CHECK(q.exec(QStringLiteral("CREATE TRIGGER cancel BEFORE INSERT ON events "
                                    "WHEN NEW.sequence='51' BEGIN SELECT RAISE(ROLLBACK,'fail'); END")));
    });
    CHECK(!store.append(sample(51)).isEmpty());
    CHECK(store.append(sample(52)).isEmpty());
    const auto page = readPage(store, 5);
    CHECK(page.rows.size() == 50 && page.rows[0].event.sequence == 52);
    CHECK(page.rows[1].event.sequence == 50);
}

Event transition()
{
    auto e = sample(10001);
    e.utc = UtcTime{1h};
    e.type = doors_on;
    e.facts = FrameFacts{420, 60, true};
    return e;
}

Event nextRun()
{
    auto e = sample(1);
    e.run_id.front() = 77;
    return e;
}

// The expected contents come from the fixture, independently of the SQLite reader.
void verifyFull(HistoryStore &store, bool hasA, bool hasB)
{
    std::int64_t id = 10000 + hasA + hasB;
    std::optional<std::int64_t> before;
    for (unsigned i = 1; i <= 200; ++i) {
        const auto page = readPage(store, i, before);
        CHECK(page.rows.size() == 50);
        for (const auto &row : page.rows) {
            const auto expected = id <= 10000 ? sample(static_cast<unsigned>(id))
                                : hasA && id == 10001 ? transition() : nextRun();
            const auto &e = row.event;
            CHECK(row.id == id && e.run_id == expected.run_id && e.sequence == expected.sequence);
            CHECK(e.session == expected.session && e.utc == expected.utc);
            CHECK(e.frame_number == expected.frame_number && e.type == expected.type);
            const auto &facts = std::get<FrameFacts>(e.facts);
            CHECK(facts.speed_tenths_kmh == 420 && facts.speed_limit_kmh == 60);
            CHECK(facts.doors_open == (e.type == doors_on));
            if (id == page.rows.front().id || id == page.rows.back().id)
                CHECK(eventCard(e) == eventCard(expected));
            --id;
        }
        before = page.rows.back().id;
    }
    CHECK(readPage(store, 201, before).rows.empty());
}

// T-11. The expected order comes from the input trace, never from a SELECT
// or from the model's event callback. Only the wall clock jumps.
void verifyClockOrder(HistoryStore &store, const std::vector<Event> &recent)
{
    std::int64_t id = 9999 + static_cast<std::int64_t>(recent.size());
    std::optional<std::int64_t> before;
    for (unsigned pageNumber = 1; pageNumber <= 200; ++pageNumber) {
        const auto page = readPage(store, pageNumber, before);
        CHECK(page.rows.size() == 50);
        for (const auto &row : page.rows) {
            CHECK(row.id == id);
            const auto expected = id < 10000 ? sample(static_cast<unsigned>(id))
                                             : recent.at(static_cast<std::size_t>(id - 10000));
            const auto &actual = row.event;
            CHECK(actual.run_id == expected.run_id && actual.sequence == expected.sequence);
            CHECK(actual.frame_number == expected.frame_number && actual.type == expected.type);
            CHECK(actual.utc == expected.utc && actual.session == expected.session);
            const auto &facts = std::get<FrameFacts>(actual.facts);
            const auto &reference = std::get<FrameFacts>(expected.facts);
            CHECK(facts.speed_tenths_kmh == reference.speed_tenths_kmh);
            CHECK(facts.speed_limit_kmh == reference.speed_limit_kmh);
            CHECK(facts.doors_open == reference.doors_open);
            if (id >= 10000)
                CHECK(eventCard(actual) == eventCard(expected));
            --id;
        }
        before = page.rows.back().id;
    }
    CHECK(before == static_cast<std::int64_t>(recent.size()));
    CHECK(readPage(store, 201, before).rows.empty());
}

void clockChange(const QString &file, UtcTime jump, bool doubleTransition)
{
    seed(file, 9999);
    const RunId current{88};
    auto utc = UtcTime{48h};
    std::vector<Event> recent{{current, 1, 2, utc, 40, connected, FrameFacts{420, 60, false}}};
    {
        HistoryStore store;
        CHECK(store.open(file).isEmpty());
        TripModel model(2, current, [&] { return utc; });
        model.onEvent([&](const Event &e) { CHECK(store.append(e).isEmpty()); });
        auto step = [&](unsigned frame, unsigned speed, bool open) {
            const auto at = InputTime{} + (frame - 40) * 100ms;
            const TelemetryInput input{frame, 2, speed, 60, -25, 480, 3100, 850, open};
            CHECK(model.ingest(input, at) == IngestResult::accepted);
            CHECK(model.lastAccepted() == at && model.snapshot().age == 0ms);
            model.advance(at + 25ms);
            CHECK(model.snapshot().age == 25ms && model.snapshot().connection == Connection::live);
            CHECK(model.snapshot().accepted_frames == frame - 39);
            CHECK(model.journal().size() == recent.size());
            for (std::size_t i = 0; i < recent.size(); ++i)
                CHECK(eventCard(model.journal()[i]) == eventCard(recent[recent.size() - i - 1]));
            verifyClockOrder(store, recent);
        };
        step(40, 420, false);
        utc = jump;
        model.advance(InputTime{} + 75ms);
        CHECK(model.snapshot().age == 75ms && model.snapshot().connection == Connection::live);
        recent.push_back({current, 2, 2, jump, 41, doors_on, FrameFacts{420, 60, true}});
        step(41, 420, true);
        const auto expectedUtc = jump == UtcTime{1h} ? QStringLiteral("1970-01-01T01:00:00.000Z")
                                                     : QStringLiteral("1970-01-04T00:00:00.000Z");
        CHECK(eventCard(model.journal().front()).value("utc").toString() == expectedUtc);
        if (doubleTransition) {
            recent.push_back({current, 3, 2, jump, 42, doors_off, FrameFacts{610, 60, false}});
            recent.push_back({current, 4, 2, jump, 42, speed_on, FrameFacts{610, 60, false}});
            step(42, 610, false);
        }
        model.advance(*model.lastAccepted() + 1499ms);
        CHECK(model.snapshot().connection == Connection::live && model.journal().size() == recent.size());
    }
    HistoryStore reopened;
    CHECK(reopened.open(file).isEmpty());
    verifyClockOrder(reopened, recent);
}

void rollback(const QString &file, WriteStep fail)
{
    seed(file, 10000);
    {
        HistoryStore store;
        CHECK(store.open(file).isEmpty());
        std::vector<WriteStep> trace;
        CHECK(!store.append(transition(), [&](WriteStep step) {
            trace.push_back(step);
            return step != fail;
        }).isEmpty());
        std::vector<WriteStep> expected{inserted};
        if (fail == evicted)
            expected.push_back(evicted);
        CHECK(trace == expected);
        {
            HistoryStore reader;
            CHECK(reader.open(file).isEmpty());
            verifyFull(reader, false, false);
        }
        const auto previous = readPage(store, 1, 101);
        range(previous, 100, 51);
        CHECK(store.append(nextRun(), [](WriteStep step) { return step != committed; }).isEmpty());
        range(readPage(store, 2, previous.rows.back().id), 50, 2);
    }
    HistoryStore reopened;
    CHECK(reopened.open(file).isEmpty());
    verifyFull(reopened, false, true);
}

const auto childFile = QStringLiteral("isolated.db");

int writer(WriteStep stop, const QString &token)
{
    // Never accept a database path. Only the first child in a fresh, private
    // directory can create the fixture. Replays must leave recovery files alone.
    const auto dir = QDir::current();
    const auto id = QUuid::fromString(token);
    if (id.isNull() || id.toString(QUuid::WithoutBraces) != token || dir.dirName() != token
        || !dir.isEmpty(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot))
        return 2;
    QFile output(childFile);
    if (!output.open(QIODevice::WriteOnly | QIODevice::NewOnly))
        return 2;
    output.close();
    seed(childFile, 10000);
    HistoryStore store;
    CHECK(store.open(childFile).isEmpty());
    const auto error = store.append(transition(), [&](WriteStep step) {
        std::printf("%d\n", static_cast<int>(step));
        std::fflush(stdout);
        if (step == stop) {
            std::getchar(); // Parent holds stdin open until it kills this process.
            std::_Exit(EXIT_FAILURE);
        }
        return true;
    });
    std::fprintf(stderr, "Unexpected return from append: %s\n", qPrintable(error));
    return EXIT_FAILURE;
}

void rejectWriter(const QString &work, const QStringList &arguments)
{
    // Include any journal left by a killed writer, before opening SQLite again.
    const auto contents = [&] {
        QMap<QString, QByteArray> result;
        const QDir dir(work);
        const auto files = dir.entryList(QDir::Files | QDir::Hidden | QDir::System);
        for (const auto &name : files) {
            QFile input(dir.filePath(name));
            CHECK(input.open(QIODevice::ReadOnly));
            result.insert(name, input.readAll());
            CHECK(input.error() == QFile::NoError);
        }
        return result;
    };
    const auto before = contents();
    QProcess child;
    child.setWorkingDirectory(work);
    child.start(QCoreApplication::applicationFilePath(), arguments);
    child.closeWriteChannel();
    CHECK(child.waitForFinished(10000) && child.exitStatus() == QProcess::NormalExit);
    CHECK(child.exitCode() == 2 && child.readAllStandardOutput().isEmpty());
    CHECK(contents() == before);
}

void writerArguments()
{
    QTemporaryDir dir;
    CHECK(dir.isValid());
    const auto token = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto work = dir.filePath(token);
    CHECK(QDir().mkdir(work));
    const auto file = QDir(work).filePath(childFile);
    const auto phase = QString::number(static_cast<int>(committed));
    for (const auto bad : {"", "-1", "3", "2x", "+2", "02", " 2"}) {
        rejectWriter(work, {QStringLiteral("--writer"), QString::fromLatin1(bad), token});
        CHECK(QDir(work).isEmpty());
    }
    rejectWriter(work, {QStringLiteral("--writer"), phase,
                        QUuid::createUuid().toString(QUuid::WithoutBraces)});
    CHECK(QDir(work).isEmpty());
    // Both the old filename interface and a valid token in an occupied
    // directory must leave even a full, writable database byte-for-byte intact.
    seed(file, 10000);
    CHECK(QFile(file).size() > 0);
    rejectWriter(work, {QStringLiteral("--writer"), file, phase});
    rejectWriter(work, {QStringLiteral("--writer"), phase, token});
}

void interrupted(WriteStep stop)
{
    QTemporaryDir dir;
    CHECK(dir.isValid());
    const auto token = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto work = dir.filePath(token);
    CHECK(QDir().mkdir(work));
    const auto file = QDir(work).filePath(childFile);
    const QStringList args{QStringLiteral("--writer"), QString::number(static_cast<int>(stop)), token};
    QProcess child;
    child.setWorkingDirectory(work);
    child.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    child.start(QCoreApplication::applicationFilePath(), args);
    CHECK(child.waitForStarted(5000));
    for (const auto step : {inserted, evicted, committed}) {
        while (!child.canReadLine())
            CHECK(child.waitForReadyRead(5000));
        CHECK(child.readLine().trimmed() == QByteArray::number(static_cast<int>(step)));
        if (step == stop)
            break;
    }
    child.kill();
    CHECK(child.waitForFinished(5000) && child.exitStatus() == QProcess::CrashExit);
    rejectWriter(work, args);
    HistoryStore store;
    CHECK(store.open(file).isEmpty());
    verifyFull(store, stop == committed, false);
    CHECK(store.append(nextRun()).isEmpty());
    verifyFull(store, stop == committed, true);
}
} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const auto args = app.arguments();
    if (args.size() != 1) {
        if (args.size() == 4 && args[1] == QStringLiteral("--writer")) {
            for (const auto step : {inserted, evicted, committed})
                if (args[2] == QString::number(static_cast<int>(step)))
                    return writer(step, args[3]);
        }
        return 2;
    }
    QTemporaryDir dir;
    CHECK(dir.isValid());
    HistoryStore unavailable;
    CHECK(!unavailable.open(dir.path()).isEmpty());
    restart(dir.filePath(QStringLiteral("restart.db")));
    pagination(dir.filePath(QStringLiteral("one.db")), 1);
    pagination(dir.filePath(QStringLiteral("many.db")), 50);
    failures(dir.filePath(QStringLiteral("failures.db")));
    clockChange(dir.filePath(QStringLiteral("backward.db")), UtcTime{1h}, false);
    clockChange(dir.filePath(QStringLiteral("same.db")), UtcTime{1h}, true);
    clockChange(dir.filePath(QStringLiteral("forward.db")), UtcTime{72h}, false);
    rollback(dir.filePath(QStringLiteral("insert.db")), inserted);
    rollback(dir.filePath(QStringLiteral("delete.db")), evicted);
    writerArguments();
    for (const auto step : {inserted, evicted, committed})
        interrupted(step);
}
