#include "history_store.hpp"

#include <QSqlError>
#include <QSqlQuery>
#include <QUuid>
#include <QVariant>

#include <algorithm>
#include <chrono>

namespace peregon {
namespace {

using namespace std::chrono;

// Store the unsigned sequence as decimal text. Only the DB key orders rows.
constexpr auto schema = R"sql(
    CREATE TABLE IF NOT EXISTS events(
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        run BLOB NOT NULL CHECK(length(run) = 16),
        sequence TEXT NOT NULL,
        session INTEGER NOT NULL CHECK(session BETWEEN 1 AND 65535),
        utc_ms INTEGER NOT NULL,
        frame INTEGER NOT NULL CHECK(frame BETWEEN 0 AND 4294967295),
        kind INTEGER NOT NULL CHECK(kind BETWEEN 0 AND 6),
        speed INTEGER, speed_limit INTEGER, doors INTEGER, age INTEGER, threshold INTEGER,
        UNIQUE(run, sequence),
        CHECK(CASE WHEN kind = 1 THEN
            speed IS NULL AND speed_limit IS NULL AND doors IS NULL AND
            age IS NOT NULL AND threshold IS NOT NULL AND age >= threshold AND threshold > 0
        ELSE
            speed IS NOT NULL AND speed BETWEEN 0 AND 1600 AND
            speed_limit IS NOT NULL AND speed_limit BETWEEN 1 AND 160 AND
            doors IS NOT NULL AND doors IN (0,1) AND age IS NULL AND threshold IS NULL
        END)
    ) STRICT
)sql";

static_assert(int(EventType::connected) == 0 && int(EventType::lost) == 1
              && int(EventType::restored) == 2 && int(EventType::doors_on) == 3
              && int(EventType::doors_off) == 4 && int(EventType::speed_on) == 5
              && int(EventType::speed_off) == 6);

QString problem(const QSqlError &error)
{
    return error.text().isEmpty() ? QStringLiteral("Ошибка SQLite") : error.text();
}

bool decode(const QSqlQuery &query, HistoryRow &row)
{
    auto &event = row.event;
    row.id = query.value(0).toLongLong();
    const auto run = query.value(1).toByteArray();
    bool ok = false;
    event.sequence = query.value(2).toString().toULongLong(&ok);
    const auto utc = milliseconds{query.value(4).toLongLong()};
    // The first display millisecond may start before system_clock::min().
    constexpr auto earliest = floor<milliseconds>(UtcTime::min().time_since_epoch());
    const int kind = query.value(6).toInt();
    if (!ok || !event.sequence || row.id <= 0 || run.size() != qsizetype(event.run_id.size())
        || utc < earliest
        || utc > floor<milliseconds>(UtcTime::max().time_since_epoch())
        || kind < 0 || kind > 6)
        return false;
    std::copy_n(reinterpret_cast<const std::uint8_t *>(run.constData()), event.run_id.size(),
                event.run_id.begin());
    event.session = static_cast<std::uint16_t>(query.value(3).toUInt());
    event.utc = utc == earliest ? UtcTime::min() : UtcTime{utc};
    event.frame_number = query.value(5).toUInt();
    event.type = static_cast<EventType>(kind);
    if (event.type == EventType::lost) {
        event.facts = LossFacts{milliseconds{query.value(10).toLongLong()},
                                milliseconds{query.value(11).toLongLong()}};
    } else {
        event.facts = FrameFacts{static_cast<std::uint16_t>(query.value(7).toUInt()),
                                 static_cast<std::uint16_t>(query.value(8).toUInt()),
                                 query.value(9).toBool()};
    }
    return true;
}

} // namespace

HistoryStore::~HistoryStore()
{
    if (!connection_.isEmpty()) {
        database_.close();
        database_ = QSqlDatabase{};
        QSqlDatabase::removeDatabase(connection_);
    }
}

QString HistoryStore::open(const QString &file)
{
    if (!connection_.isEmpty() || file.isEmpty())
        return QStringLiteral("Неверный путь или повторное открытие журнала");
    connection_ = QUuid::createUuid().toString();
    database_ = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection_);
    database_.setDatabaseName(file);
    database_.setConnectOptions(QStringLiteral("QSQLITE_BUSY_TIMEOUT=250"));
    return ensureOpen();
}

QString HistoryStore::ensureOpen()
{
    if (database_.isOpen())
        return {};
    if (!database_.open())
        return problem(database_.lastError());

    QSqlQuery query(database_);
    auto fail = [&](QString reason) {
        query.finish();
        database_.close();
        return reason;
    };
    if (!query.exec(QStringLiteral("PRAGMA journal_mode=DELETE")) || !query.next()
        || query.value(0).toString() != QStringLiteral("delete"))
        return fail(QStringLiteral("Недоступен дисковый журнал SQLite"));
    query.finish();
    if (!query.exec(QStringLiteral("PRAGMA synchronous=FULL"))
        || !query.exec(QString::fromLatin1(schema))
        || !query.exec(QStringLiteral("SELECT id, run, sequence, session, utc_ms, frame, kind, "
                                      "speed, speed_limit, doors, age, threshold FROM events LIMIT 0")))
        return fail(problem(query.lastError()));
    return {};
}

QString HistoryStore::append(const Event &event, const WriteObserver &observe)
{
    if (!event.sequence || (event.type == EventType::lost)
                               != std::holds_alternative<LossFacts>(event.facts))
        return QStringLiteral("Неверные факты события");
    if (auto error = ensureOpen(); !error.isEmpty())
        return error;
    if (!database_.transaction())
        return problem(database_.lastError());
    QSqlQuery query(database_);
    auto fail = [&](QString reason) {
        // SQLite can already have rolled back (e.g. SQLITE_FULL). If the
        // transaction state is uncertain, reopen for the next operation.
        query.finish();
        if (!database_.rollback())
            database_.close();
        return reason;
    };

    if (!query.prepare(QStringLiteral("INSERT INTO events "
            "(run,sequence,session,utc_ms,frame,kind,speed,speed_limit,doors,age,threshold) "
            "VALUES(?,?,?,?,?,?,?,?,?,?,?)")))
        return fail(problem(query.lastError()));
    query.addBindValue(QByteArray(reinterpret_cast<const char *>(event.run_id.data()),
                                  qsizetype(event.run_id.size())));
    query.addBindValue(QString::number(event.sequence));
    query.addBindValue(int(event.session));
    query.addBindValue(qlonglong(floor<milliseconds>(event.utc.time_since_epoch()).count()));
    query.addBindValue(qlonglong(event.frame_number));
    query.addBindValue(int(event.type));
    if (const auto *frame = std::get_if<FrameFacts>(&event.facts)) {
        query.addBindValue(int(frame->speed_tenths_kmh));
        query.addBindValue(int(frame->speed_limit_kmh));
        query.addBindValue(int(frame->doors_open));
        query.addBindValue(QVariant{});
        query.addBindValue(QVariant{});
    } else {
        const auto &loss = std::get<LossFacts>(event.facts);
        query.addBindValue(QVariant{});
        query.addBindValue(QVariant{});
        query.addBindValue(QVariant{});
        query.addBindValue(qlonglong(loss.age.count()));
        query.addBindValue(qlonglong(loss.threshold.count()));
    }
    if (!query.exec())
        return fail(problem(query.lastError()));
    if (observe && !observe(WriteStep::inserted))
        return fail(QStringLiteral("Отмена после вставки"));

    if (!query.exec(QStringLiteral("DELETE FROM events WHERE id = (SELECT min(id) FROM events) "
                                   "AND (SELECT count(*) FROM events) > 10000")))
        return fail(problem(query.lastError()));
    if (query.numRowsAffected() > 0 && observe && !observe(WriteStep::evicted))
        return fail(QStringLiteral("Отмена после удаления"));
    if (!database_.commit())
        return fail(problem(database_.lastError()));
    if (observe)
        observe(WriteStep::committed);
    return {};
}

HistoryPage HistoryStore::read(HistoryRequest request)
{
    if (auto error = ensureOpen(); !error.isEmpty())
        return {request, {}, error.toStdString()};
    HistoryPage page{request, {}, {}};
    QSqlQuery query(database_);
    QString sql = QStringLiteral("SELECT id, run, sequence, session, utc_ms, frame, kind, "
                                 "speed, speed_limit, doors, age, threshold FROM events");
    if (request.before)
        sql += QStringLiteral(" WHERE id < ?");
    sql += QStringLiteral(" ORDER BY id DESC LIMIT %1").arg(history_page_size);
    if (!query.prepare(sql))
        return {request, {}, problem(query.lastError()).toStdString()};
    if (request.before)
        query.addBindValue(qlonglong(*request.before));
    if (!query.exec())
        return {request, {}, problem(query.lastError()).toStdString()};
    while (query.next()) {
        if (!decode(query, page.rows.emplace_back()))
            return {request, {}, "Повреждённая запись журнала"};
    }
    if (query.lastError().isValid())
        return {request, {}, problem(query.lastError()).toStdString()};
    return page;
}

} // namespace peregon
