#include "panel.hpp"
#include "event_card.hpp"
#include "trip.hpp"

#include <QQuickView>
#include <QQuickItem>
#include <QUrl>
#include <QVariantList>
#include <QVariantMap>

namespace {

template<typename T>
QString value(const std::optional<T> &number)
{
    return number ? QString::number(*number) : QStringLiteral("—");
}

QVariantMap qualityState(const peregon::LinkQuality &quality)
{
    // QML numbers lose integer precision above 2^53. Only the bar heights
    // need floating point arithmetic, so keep every readout as decimal text.
    QStringList recent;
    recent.reserve(qsizetype(quality.recent_ms.size()));
    for (const auto interval : quality.recent_ms)
        recent.append(QString::number(interval));
    return {
        {QStringLiteral("gaps"), QString::number(quality.gaps)},
        {QStringLiteral("saturated"), quality.gaps_saturated},
        {QStringLiteral("intervals"), QString::number(quality.intervals)},
        {QStringLiteral("min"), value(quality.min_ms)},
        {QStringLiteral("max"), value(quality.max_ms)},
        {QStringLiteral("last"), value(quality.last_ms)},
        {QStringLiteral("outages"), QString::number(quality.outages)},
        {QStringLiteral("recoveries"), QString::number(quality.recoveries)},
        {QStringLiteral("lostFrame"), value(quality.last_lost_frame)},
        {QStringLiteral("restoredFrame"), value(quality.last_restored_frame)},
        {QStringLiteral("lastOutage"), value(quality.last_outage_ms)},
        {QStringLiteral("recent"), recent},
    };
}

QString speed(const std::optional<std::uint16_t> &tenths)
{
    if (!tenths)
        return QStringLiteral("—");
    return QStringLiteral("%1,%2").arg(*tenths / 10).arg(*tenths % 10);
}

QString effort(const std::optional<std::int16_t> &percent)
{
    if (!percent)
        return QStringLiteral("—");
    if (*percent < 0)
        return QStringLiteral("Торможение %1 %").arg(-*percent);
    if (*percent > 0)
        return QStringLiteral("Тяга %1 %").arg(*percent);
    return QStringLiteral("Выбег");
}

QVariantList journalCards(QQuickView &view, const std::deque<peregon::Event> &journal)
{
    // Events never change after recording. New readings with the same journal
    // can reuse the detached descriptions without reformatting 200 dates.
    const auto previous = view.property("journalCards").toList();
    if (journal.empty()) {
        if (!previous.empty())
            view.setProperty("journalCards", QVariantList{});
        return {};
    }
    const auto newest = peregon::eventCard(journal.front());
    if (previous.size() == qsizetype(journal.size()) && previous.front().toMap() == newest)
        return previous;
    QVariantList rows;
    rows.reserve(qsizetype(journal.size()));
    rows.append(newest);
    for (std::size_t i = 1; i < journal.size(); ++i)
        rows.append(peregon::eventCard(journal[i]));
    view.setProperty("journalCards", rows);
    return rows;
}

QVariantMap panelState(QQuickView &view, const peregon::TripSnapshot &snapshot,
                       const peregon::InputStats &stats,
                       const PanelSourceStatus &source,
                       const std::deque<peregon::Event> &journal)
{
    using peregon::Alarm;
    using peregon::Connection;
    const auto connection = !source.open
        ? QStringLiteral("Ошибка приёма")
        : snapshot.connection == Connection::live
            ? QStringLiteral("На связи")
            : snapshot.connection == Connection::lost ? QStringLiteral("Нет связи")
                                                      : QStringLiteral("Ожидание данных");
    QVariantMap state{
        {QStringLiteral("session"), snapshot.session},
        {QStringLiteral("connection"), connection},
        {QStringLiteral("live"), source.open && snapshot.connection == Connection::live},
        {QStringLiteral("lost"), snapshot.connection == Connection::lost},
        {QStringLiteral("revision"), QString::number(source.revision)},
        {QStringLiteral("quality"), qualityState(source.quality)},
        {QStringLiteral("frame"), snapshot.frame_number
             ? QVariant::fromValue<qulonglong>(*snapshot.frame_number) : QVariant{}},
        {QStringLiteral("age"), snapshot.age ? QString::number(snapshot.age->count())
                                             : QStringLiteral("—")},
        {QStringLiteral("speed"), speed(snapshot.speed_tenths_kmh)},
        {QStringLiteral("limit"), value(snapshot.speed_limit_kmh)},
        {QStringLiteral("effort"), effort(snapshot.effort_percent)},
        {QStringLiteral("pressure"), value(snapshot.pressure_kpa)},
        {QStringLiteral("voltage"), value(snapshot.voltage_v)},
        {QStringLiteral("distance"), value(snapshot.distance_m)},
        {QStringLiteral("doors"), snapshot.doors_open
             ? (*snapshot.doors_open ? QStringLiteral("Открыты") : QStringLiteral("Закрыты"))
             : QStringLiteral("—")},
        {QStringLiteral("doorsAlarm"), snapshot.doors_alarm != Alarm::inactive},
        {QStringLiteral("doorsConfirmed"), snapshot.doors_alarm == Alarm::active},
        {QStringLiteral("speedAlarm"), snapshot.speed_alarm != Alarm::inactive},
        {QStringLiteral("speedConfirmed"), snapshot.speed_alarm == Alarm::active},
        {QStringLiteral("accepted"), QString::number(snapshot.accepted_frames)},
        {QStringLiteral("length"), QVariant::fromValue<qulonglong>(snapshot.rejected.length)},
        {QStringLiteral("signature"), QVariant::fromValue<qulonglong>(snapshot.rejected.signature)},
        {QStringLiteral("version"), QVariant::fromValue<qulonglong>(snapshot.rejected.version)},
        {QStringLiteral("flags"), QVariant::fromValue<qulonglong>(snapshot.rejected.flags)},
        {QStringLiteral("crc"), QVariant::fromValue<qulonglong>(snapshot.rejected.crc)},
        {QStringLiteral("range"), QVariant::fromValue<qulonglong>(snapshot.rejected.range)},
        {QStringLiteral("sessionRejected"), QVariant::fromValue<qulonglong>(snapshot.rejected.session)},
        {QStringLiteral("duplicate"), QVariant::fromValue<qulonglong>(snapshot.rejected.duplicate)},
        {QStringLiteral("old"), QVariant::fromValue<qulonglong>(snapshot.rejected.old_or_ambiguous)},
        {QStringLiteral("discardedPause"), QVariant::fromValue<qulonglong>(stats.discarded_pause)},
        {QStringLiteral("discardedError"), QVariant::fromValue<qulonglong>(stats.discarded_error)},
        {QStringLiteral("inputFailures"), QVariant::fromValue<qulonglong>(stats.failures)},
        {QStringLiteral("inputFault"), stats.fault},
        {QStringLiteral("udpOpen"), source.open},
        {QStringLiteral("udpPort"), source.port},
        {QStringLiteral("udpError"), source.error},
        {QStringLiteral("httpStatus"), source.httpStatus},
        {QStringLiteral("sqliteStatus"), source.storage.sqliteStatus},
        {QStringLiteral("httpFailed"), source.httpFailed},
        {QStringLiteral("unsaved"), QString::number(source.storage.unsaved)},
        {QStringLiteral("storageWarning"), source.storage.warning},
        {QStringLiteral("history"), source.storage.history},
        {QStringLiteral("shuttingDown"), source.storage.closing},
        {QStringLiteral("shutdownDone"), source.storage.done},
        {QStringLiteral("events"), journalCards(view, journal)},
    };
    return state;
}

} // namespace

bool load_panel(QQuickView &view, const peregon::TripSnapshot &snapshot,
                const peregon::InputStats &stats, const PanelSourceStatus &source,
                const std::deque<peregon::Event> &journal)
{
    view.setTitle(QStringLiteral("Перегон · Учебный стенд"));
    view.setMinimumSize({1024, 720});
    view.setResizeMode(QQuickView::SizeRootObjectToView);
    view.setInitialProperties(
        {{QStringLiteral("snapshot"), panelState(view, snapshot, stats, source, journal)}});
    view.setSource(QUrl(QStringLiteral("qrc:/qml/Main.qml")));
    return view.status() == QQuickView::Ready && view.rootObject() != nullptr;
}

void update_panel(QQuickView &view, const peregon::TripSnapshot &snapshot,
                  const peregon::InputStats &stats, const PanelSourceStatus &source,
                  const std::deque<peregon::Event> &journal)
{
    if (view.rootObject())
        view.rootObject()->setProperty("snapshot", panelState(view, snapshot, stats, source, journal));
}
