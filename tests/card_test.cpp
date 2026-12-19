#include "event_card.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {
using namespace peregon;
using namespace std::chrono_literals;
using enum EventType;

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "card_test.cpp:%d: %s\n", __LINE__, #condition); \
    std::exit(EXIT_FAILURE); \
} } while (false)

constexpr RunId run{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

struct Explanation {
    const char *title;
    const char *reason;
    const char *check;
};

constexpr Explanation moving{"Двери открыты в движении",
    "Скорость выше нуля при открытых дверях.",
    "Сверьте флаг дверей и скорость в сценарии."};
constexpr Explanation speeding{"Превышение скорости",
    "Скорость выше лимита в этом кадре.",
    "Сверьте скорость и заданный лимит в сценарии."};
constexpr Explanation loss{"Потеря связи",
    "Истёк срок ожидания следующего принятого кадра. Причина на уровне оборудования неизвестна.",
    "Проверьте отправку симулятора, адрес, сеанс и счётчики отказов приёма."};
constexpr Explanation recovery{"Связь восстановлена",
    "После потери связи принят новый допустимый кадр.",
    "Сверьте номер кадра и убедитесь, что поток продолжается."};

void cards()
{
    UtcTime utc{24h};
    TripModel model{65535, run, [&] { return utc; }};
    const auto &journal = model.journal();
    std::vector<QVariantMap> saved;
    auto feed = [&](std::chrono::milliseconds at, unsigned frame, unsigned speed,
                    unsigned limit, bool open) {
        utc = UtcTime{24h + at};
        const TelemetryInput input{frame, 65535, speed, limit, -25, 480, 3100, 850, open};
        CHECK(model.ingest(input, InputTime{at}) == IngestResult::accepted);
    };
    auto expect = [&](EventType type, unsigned frame, const char *time, const char *facts,
                      Explanation text) {
        CHECK(journal.size() > saved.size());
        const auto &event = journal[journal.size() - saved.size() - 1];
        CHECK(event.type == type);
        const auto card = eventCard(event);
        const auto sequence = QString::number(static_cast<qulonglong>(saved.size() + 1));
        auto field = [&](const char *name, const QString &expected) {
            const auto actual = card.value(QString::fromLatin1(name)).toString();
            if (actual != expected) {
                std::fprintf(stderr, "Event %s, %s: expected '%s', got '%s'\n",
                             qPrintable(sequence), name, qPrintable(expected), qPrintable(actual));
                std::exit(EXIT_FAILURE);
            }
        };
        field("sequence", sequence);
        field("key", QStringLiteral("01020304-0506-0708-090a-0b0c0d0e0f10/") + sequence);
        field("session", QStringLiteral("65535"));
        field("frame", QString::number(frame));
        field("utc", QStringLiteral("1970-01-02T00:00:") + QString::fromLatin1(time));
        field("title", QString::fromUtf8(text.title));
        field("facts", QString::fromUtf8(facts));
        field("reason", QString::fromUtf8(text.reason));
        field("check", QString::fromUtf8(text.check));
        saved.push_back(card);
    };

    // T-09. Read both frames before inspecting any of their transitions.
    feed(0ms, 40, 590, 60, false);
    expect(connected, 40, "00.000Z", "Скорость 59,0 км/ч · лимит 60 км/ч · двери закрыты",
           {"Подключение", "Первый принятый кадр сеанса.", "Сверьте номер сеанса с симулятором."});
    feed(250ms, 41, 610, 60, true);
    feed(250ms, 42, 590, 60, false);
    CHECK(journal.size() == 5);
    const auto high = "Скорость 61,0 км/ч · лимит 60 км/ч · двери открыты";
    const auto low = "Скорость 59,0 км/ч · лимит 60 км/ч · двери закрыты";
    expect(doors_on, 41, "00.250Z", high, moving);
    expect(speed_on, 41, "00.250Z", high, speeding);
    expect(doors_off, 42, "00.250Z", low, {"Тревога дверей снята",
        "Двери закрылись во время движения.", "Проверьте флаг закрытия дверей в сценарии."});
    expect(speed_off, 42, "00.250Z", low, {"Скорость в норме",
        "Скорость не выше порога снятия 59,0 км/ч. Это лимит кадра минус 1,0 км/ч.",
        "Сверьте лимит и порог снятия 59,0 км/ч."});

    feed(300ms, 43, 601, 61, false);
    feed(310ms, 44, 601, 60, false);
    expect(speed_on, 44, "00.310Z", "Скорость 60,1 км/ч · лимит 60 км/ч · двери закрыты", speeding);
    feed(320ms, 45, 601, 61, false);
    CHECK(journal.size() == 6 && model.snapshot().speed_alarm == Alarm::active);
    feed(330ms, 46, 600, 61, false);
    expect(speed_off, 46, "00.330Z", "Скорость 60,0 км/ч · лимит 61 км/ч · двери закрыты",
           {"Скорость в норме",
            "Скорость не выше порога снятия 60,0 км/ч. Это лимит кадра минус 1,0 км/ч.",
            "Сверьте лимит и порог снятия 60,0 км/ч."});

    feed(340ms, 47, 1, 2, true);
    expect(doors_on, 47, "00.340Z", "Скорость 0,1 км/ч · лимит 2 км/ч · двери открыты", moving);
    feed(350ms, 48, 0, 2, true);
    expect(doors_off, 48, "00.350Z", "Скорость 0,0 км/ч · лимит 2 км/ч · двери открыты",
           {"Тревога дверей снята", "Поезд остановился с открытыми дверями.",
            "Проверьте нулевую скорость в сценарии."});
    feed(360ms, 49, 3, 2, true);
    expect(doors_on, 49, "00.360Z", "Скорость 0,3 км/ч · лимит 2 км/ч · двери открыты", moving);
    feed(370ms, 50, 0, 2, false);
    expect(doors_off, 50, "00.370Z", "Скорость 0,0 км/ч · лимит 2 км/ч · двери закрыты",
           {"Тревога дверей снята", "Двери закрылись, скорость стала нулевой.",
            "Сверьте закрытие дверей и нулевую скорость в сценарии."});

    model.advance(InputTime{1869ms});
    CHECK(journal.size() == 11);
    feed(1870ms, 51, 122, 12, false);
    expect(lost, 50, "01.870Z", "Возраст 1500 мс · порог 1500 мс", loss);
    const auto before = "Скорость 12,2 км/ч · лимит 12 км/ч · двери закрыты";
    expect(restored, 51, "01.870Z", before, recovery);
    expect(speed_on, 51, "01.870Z", before, speeding);
    feed(3375ms, 52, 122, 14, false);
    expect(lost, 51, "03.375Z", "Возраст 1505 мс · порог 1500 мс", loss);
    const auto after = "Скорость 12,2 км/ч · лимит 14 км/ч · двери закрыты";
    expect(restored, 52, "03.375Z", after, recovery);
    expect(speed_off, 52, "03.375Z", after, {"Скорость в норме",
        "Скорость не выше порога снятия 13,0 км/ч. Это лимит кадра минус 1,0 км/ч.",
        "Сверьте лимит и порог снятия 13,0 км/ч."});

    feed(3400ms, 53, 428, 60, false);
    CHECK(journal.size() == saved.size());
    for (std::size_t i = 0; i < saved.size(); ++i)
        CHECK(eventCard(journal[journal.size() - 1 - i]) == saved[i]);

    // Same session, first frame, sequence and UTC in a different run.
    auto other = run;
    other.back() = 0xff;
    TripModel second{65535, other, [] { return UtcTime{24h}; }};
    CHECK(second.ingest({40, 65535, 590, 60, -25, 480, 3100, 850, false}, InputTime{})
          == IngestResult::accepted);
    auto expected = saved.front();
    expected[QStringLiteral("key")] = QStringLiteral("01020304-0506-0708-090a-0b0c0d0e0fff/1");
    CHECK(eventCard(second.journal().front()) == expected);
    for (const auto &input : {TelemetryInput{41, 65535, 610, 60, -25, 480, 3100, 850, true},
                              TelemetryInput{42, 65535, 600, 60, -25, 480, 3100, 850, false}})
        CHECK(second.ingest(input, InputTime{250ms}) == IngestResult::accepted);
    CHECK(second.journal().size() == 4 && second.snapshot().speed_alarm == Alarm::active);
    const auto &last = second.journal().front();
    CHECK(last.type == doors_off && last.frame_number == 42);
    CHECK(eventCard(last).value(QStringLiteral("facts")).toString()
          == QStringLiteral("Скорость 60,0 км/ч · лимит 60 км/ч · двери закрыты"));
}
} // namespace

int main()
{
    cards();
}
