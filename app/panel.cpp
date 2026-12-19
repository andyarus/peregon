#include "panel.hpp"
#include "trip.hpp"

#include <QQuickView>
#include <QQuickItem>
#include <QUrl>
#include <QVariantList>
#include <QVariantMap>

namespace {

QString value(const std::optional<std::uint16_t> &number)
{
    return number ? QString::number(*number) : QStringLiteral("—");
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

QString eventTitle(const peregon::Event &event)
{
    using peregon::EventType;
    switch (event.type) {
    case EventType::connected: return QStringLiteral("Подключение");
    case EventType::lost: return QStringLiteral("Потеря связи");
    case EventType::restored: return QStringLiteral("Связь восстановлена");
    case EventType::doors_on: return QStringLiteral("Двери открыты в движении");
    case EventType::doors_off:
        return std::get<peregon::FrameFacts>(event.facts).doors_open
            ? QStringLiteral("Остановка с открытыми дверями")
            : QStringLiteral("Двери закрыты");
    case EventType::speed_on: return QStringLiteral("Превышение скорости");
    case EventType::speed_off: return QStringLiteral("Скорость в норме");
    }
    return {};
}

QVariantMap panelState(const peregon::TripSnapshot &snapshot, const peregon::InputStats &stats,
                       const PanelSourceStatus &source,
                       const std::deque<peregon::Event> &journal)
{
    using peregon::Alarm;
    using peregon::Connection;
    QVariantList events;
    // The panel receives newest-first copies. A later history controller can
    // replace this bounded current-run view without changing the QML contract.
    for (auto it = journal.begin(); it != journal.end() && events.size() < 4; ++it) {
        events.push_back(QVariantMap{
            {QStringLiteral("sequence"), QString::number(it->sequence)},
            {QStringLiteral("title"), eventTitle(*it)},
            {QStringLiteral("frame"), QVariant::fromValue<qulonglong>(it->frame_number)},
        });
    }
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
        {QStringLiteral("httpStatus"), QStringLiteral("Отключено (этап A)")},
        {QStringLiteral("sqliteStatus"), QStringLiteral("Отключено (этап A)")},
        {QStringLiteral("unsaved"), 0},
        {QStringLiteral("events"), events},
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
        {{QStringLiteral("snapshot"), panelState(snapshot, stats, source, journal)}});
    view.setSource(QUrl(QStringLiteral("qrc:/qml/Main.qml")));
    return view.status() == QQuickView::Ready && view.rootObject() != nullptr;
}

void update_panel(QQuickView &view, const peregon::TripSnapshot &snapshot,
                  const peregon::InputStats &stats, const PanelSourceStatus &source,
                  const std::deque<peregon::Event> &journal)
{
    if (view.rootObject())
        view.rootObject()->setProperty("snapshot", panelState(snapshot, stats, source, journal));
}
