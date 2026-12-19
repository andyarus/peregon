#include "event_card.hpp"

#include <QDateTime>
#include <QTimeZone>
#include <QUuid>

#include <chrono>

namespace peregon {
namespace {

QString tenths(int value)
{
    return QStringLiteral("%1,%2").arg(value / 10).arg(value % 10);
}

} // namespace

QVariantMap eventCard(const Event &event)
{
    const auto runId = QUuid::fromRfc4122(QByteArray(
        reinterpret_cast<const char *>(event.run_id.data()), int(event.run_id.size())))
        .toString(QUuid::WithoutBraces);
    const auto number = QString::number(event.sequence);
    const auto ms = std::chrono::floor<std::chrono::milliseconds>(event.utc.time_since_epoch());
    const auto utc = QDateTime::fromMSecsSinceEpoch(ms.count(), QTimeZone::UTC)
                         .toString(Qt::ISODateWithMs);
    QString title;
    QString facts;
    QString reason;
    QString check;
    if (event.type == EventType::lost) {
        const auto &loss = std::get<LossFacts>(event.facts);
        title = QStringLiteral("Потеря связи");
        facts = QStringLiteral("Возраст %1 мс · порог %2 мс")
                    .arg(loss.age.count()).arg(loss.threshold.count());
        reason = QStringLiteral("Истёк срок ожидания следующего принятого кадра. Причина на уровне оборудования неизвестна.");
        check = QStringLiteral("Проверьте отправку симулятора, адрес, сеанс и счётчики отказов приёма.");
    } else {
        const auto &f = std::get<FrameFacts>(event.facts);
        facts = QStringLiteral("Скорость %1 км/ч · лимит %2 км/ч · двери %3")
                    .arg(tenths(f.speed_tenths_kmh)).arg(f.speed_limit_kmh)
                    .arg(f.doors_open ? QStringLiteral("открыты") : QStringLiteral("закрыты"));
        switch (event.type) {
        case EventType::connected:
            title = QStringLiteral("Подключение");
            reason = QStringLiteral("Первый принятый кадр сеанса.");
            check = QStringLiteral("Сверьте номер сеанса с симулятором.");
            break;
        case EventType::restored:
            title = QStringLiteral("Связь восстановлена");
            reason = QStringLiteral("После потери связи принят новый допустимый кадр.");
            check = QStringLiteral("Сверьте номер кадра и убедитесь, что поток продолжается.");
            break;
        case EventType::doors_on:
            title = QStringLiteral("Двери открыты в движении");
            reason = QStringLiteral("Скорость выше нуля при открытых дверях.");
            check = QStringLiteral("Сверьте флаг дверей и скорость в сценарии.");
            break;
        case EventType::doors_off:
            title = QStringLiteral("Тревога дверей снята");
            if (f.doors_open) {
                reason = QStringLiteral("Поезд остановился с открытыми дверями.");
                check = QStringLiteral("Проверьте нулевую скорость в сценарии.");
            } else if (f.speed_tenths_kmh == 0) {
                reason = QStringLiteral("Двери закрылись, скорость стала нулевой.");
                check = QStringLiteral("Сверьте закрытие дверей и нулевую скорость в сценарии.");
            } else {
                reason = QStringLiteral("Двери закрылись во время движения.");
                check = QStringLiteral("Проверьте флаг закрытия дверей в сценарии.");
            }
            break;
        case EventType::speed_on:
            title = QStringLiteral("Превышение скорости");
            reason = QStringLiteral("Скорость выше лимита в этом кадре.");
            check = QStringLiteral("Сверьте скорость и заданный лимит в сценарии.");
            break;
        case EventType::speed_off: {
            title = QStringLiteral("Скорость в норме");
            const auto threshold = tenths(10 * f.speed_limit_kmh - 10);
            reason = QStringLiteral("Скорость не выше порога снятия %1 км/ч. Это лимит кадра минус 1,0 км/ч.").arg(threshold);
            check = QStringLiteral("Сверьте лимит и порог снятия %1 км/ч.").arg(threshold);
            break;
        }
        case EventType::lost:
            break;
        }
    }
    return {
        {QStringLiteral("key"), runId + QStringLiteral("/") + number},
        {QStringLiteral("sequence"), number},
        {QStringLiteral("session"), QString::number(event.session)},
        {QStringLiteral("utc"), utc},
        {QStringLiteral("frame"), QString::number(event.frame_number)},
        {QStringLiteral("title"), title},
        {QStringLiteral("facts"), facts},
        {QStringLiteral("reason"), reason},
        {QStringLiteral("check"), check},
    };
}

} // namespace peregon
