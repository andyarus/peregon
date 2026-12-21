#include "status_json.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

namespace {

QString alarm(peregon::Alarm value)
{
    if (value == peregon::Alarm::active)
        return QStringLiteral("active");
    return value == peregon::Alarm::unconfirmed ? QStringLiteral("unconfirmed")
                                                : QStringLiteral("inactive");
}

} // namespace

QByteArray statusJson(const peregon::TripSnapshot &trip, const peregon::InputStats &input,
                      const PanelSourceStatus &source)
{
    using peregon::Connection;
    const auto connection = !source.open ? QStringLiteral("input_error")
        : trip.connection == Connection::live ? QStringLiteral("live")
        : trip.connection == Connection::lost ? QStringLiteral("lost") : QStringLiteral("waiting");
    QJsonValue readings(QJsonValue::Null);
    if (source.open && trip.connection == Connection::live) {
        readings = QJsonObject{
            {"speed_tenths_kmh", int(*trip.speed_tenths_kmh)},
            {"speed_limit_kmh", int(*trip.speed_limit_kmh)},
            {"effort_percent", int(*trip.effort_percent)},
            {"pressure_kpa", int(*trip.pressure_kpa)},
            {"voltage_v", int(*trip.voltage_v)},
            {"distance_m", int(*trip.distance_m)},
            {"doors_open", *trip.doors_open},
        };
    }
    const auto &r = trip.rejected;
    const auto storage = !source.storage.history.value(QStringLiteral("available")).toBool()
        ? QStringLiteral("unavailable")
        : source.storage.unsaved ? QStringLiteral("degraded") : QStringLiteral("ready");
    const QJsonObject document{
        {"revision", qint64(source.revision)},
        {"session", int(trip.session)},
        {"frame", trip.frame_number ? QJsonValue(qint64(*trip.frame_number)) : QJsonValue::Null},
        {"connection", connection},
        {"age_ms", trip.age ? QJsonValue(qint64(trip.age->count())) : QJsonValue::Null},
        {"readings", readings},
        {"alarms", QJsonObject{{"doors", alarm(trip.doors_alarm)}, {"speed", alarm(trip.speed_alarm)}}},
        {"accepted_frames", qint64(trip.accepted_frames)},
        {"rejected", QJsonObject{
            {"length", qint64(r.length)}, {"signature", qint64(r.signature)},
            {"version", qint64(r.version)}, {"flags", qint64(r.flags)}, {"crc", qint64(r.crc)},
            {"range", qint64(r.range)}, {"session", qint64(r.session)},
            {"duplicate", qint64(r.duplicate)}, {"old_or_ambiguous", qint64(r.old_or_ambiguous)}}},
        {"discarded_after_pause", qint64(input.discarded_pause)},
        {"source_errors", qint64(input.failures)},
        {"discarded_after_error", qint64(input.discarded_error)},
        {"input_fault", input.fault},
        {"unsaved_events", qint64(source.storage.unsaved)},
        {"sqlite", storage},
    };
    return QJsonDocument(document).toJson(QJsonDocument::Compact);
}

QByteArray qualityJson(const QByteArray &status, const peregon::LinkQuality &quality)
{
    const auto nullable = [](auto number) {
        return number ? QJsonValue(qint64(*number)) : QJsonValue(QJsonValue::Null);
    };
    QJsonArray recent;
    for (const auto interval : quality.recent_ms)
        recent.append(qint64(interval));
    const QJsonObject metrics{
        {"gaps", qint64(quality.gaps)}, {"gaps_saturated", quality.gaps_saturated},
        {"intervals", qint64(quality.intervals)}, {"recent_ms", recent},
        {"min_ms", nullable(quality.min_ms)}, {"max_ms", nullable(quality.max_ms)},
        {"last_ms", nullable(quality.last_ms)}, {"outages", qint64(quality.outages)},
        {"recoveries", qint64(quality.recoveries)},
        {"last_outage_ms", nullable(quality.last_outage_ms)},
        {"last_lost_frame", nullable(quality.last_lost_frame)},
        {"last_restored_frame", nullable(quality.last_restored_frame)},
    };
    // statusJson always returns a non-empty compact object. Reuse its encoded fields.
    return status.chopped(1) + ",\"quality\":" + QJsonDocument(metrics).toJson(QJsonDocument::Compact)
        + '}';
}
