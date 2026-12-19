#include "input_loop.hpp"
#include "presentation.hpp"
#include "status_json.hpp"
#ifdef TEST_UDP
#include "udp_source.hpp"
#include <QDeadlineTimer>
#include <QThread>
#endif

#include <QEvent>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QQuickItem>
#include <QSGRendererInterface>
#include <QTest>

#include "source_fixture.hpp"

#include <utility>
#include <vector>

namespace {
using namespace fixture;
using enum EventType;
using std::chrono::milliseconds;

// Independent fixtures. Wire CRCs calculated with Python binascii.crc_hqx(..., 0xffff).
struct Unit {
    Sample value;
    const char *hex;
};

const Unit first{TelemetryInput{UINT32_MAX, 1, 601, 60, -25, 480, 3100, 850, true},
                 "50470101ffffffff0259003cffe701e00c1c03520001228b"};
const Unit corrected{TelemetryInput{0, 1, 590, 60, 33, 512, 3000, 700, false},
                     "5047010000000000024e003c002102000bb802bc0001ae5f"};
const Unit fresh{TelemetryInput{42, 1, 590, 60, 33, 512, 3000, 700, false},
                 "504701000000002a024e003c002102000bb802bc000159d7"};

// Interpose only at the common source boundary, including for controlled I/O faults.
struct Source final : InputSource {
#ifdef TEST_UDP
    const RunId run{2};
    UdpSource endpoint{0, [] { return InputTime{}; }};
    QUdpSocket sender;
    Source()
    {
        CHECK(endpoint.isOpen());
        CHECK(sender.bind(QHostAddress::LocalHost, 0, QUdpSocket::DontShareAddress));
    }
#else
    const RunId run{1};
    DirectSource endpoint;
#endif
    unsigned pending{};
    mutable unsigned decoded{};
    mutable bool pollError{};
    ReadStatus readStatus{ReadStatus::taken};

    void send(const Unit &unit)
    {
#ifdef TEST_UDP
        const auto bytes = QByteArray::fromHex(unit.hex);
        CHECK(sender.writeDatagram(bytes, QHostAddress::LocalHost, endpoint.port()) == bytes.size());
#else
        endpoint.queue.push_back(unit.value);
#endif
        ++pending;
    }
    InputTime openedAt() const override { return endpoint.openedAt(); }
    QueueState poll() const override
    {
        if (std::exchange(pollError, false))
            return QueueState::error;
#ifdef TEST_UDP
        QDeadlineTimer deadline(2000);
        while (pending && endpoint.poll() == QueueState::empty) {
            CHECK(!deadline.hasExpired());
            QThread::yieldCurrentThread();
        }
#endif
        const auto state = endpoint.poll();
        CHECK(state == (pending ? QueueState::available : QueueState::empty));
        return state;
    }
    ReadStatus take() override
    {
        const auto status = std::exchange(readStatus, ReadStatus::taken);
        if (status != ReadStatus::error) {
            CHECK(pending && endpoint.take() == ReadStatus::taken);
            --pending;
        }
        return status;
    }
    Sample decode() const override
    {
        ++decoded;
        return endpoint.decode();
    }
};

QQuickItem *visible(Presentation &window, const char *name)
{
    auto *item = window.scene().rootObject()->findChild<QQuickItem *>(QString::fromUtf8(name));
    CHECK(item && item->isVisible());
    return item;
}

void text(Presentation &window, const char *name, const QString &expected)
{
    const auto actual = visible(window, name)->property("text").toString();
    if (actual != expected)
        qCritical() << name << "expected" << expected << "got" << actual;
    CHECK(actual == expected);
}

void transfer(Presentation &window)
{
    const auto count = window.transfers();
    QEvent update(QEvent::UpdateRequest);
    QCoreApplication::sendEvent(&window, &update);
    CHECK(window.transfers() == count + 1);
}

void lossCard(Presentation &window)
{
    const auto point = visible(window, "overviewGesture")->mapToScene(QPointF(15, 15)).toPoint();
    QTest::mouseClick(&window, Qt::LeftButton, Qt::NoModifier, point);
    transfer(window);
    text(window, "cardTitle", QStringLiteral("Потеря связи"));
#ifdef TEST_UDP
    text(window, "cardKey", QStringLiteral("02000000-0000-0000-0000-000000000000/4"));
#else
    text(window, "cardKey", QStringLiteral("01000000-0000-0000-0000-000000000000/4"));
#endif
    text(window, "cardBody", QStringLiteral(
        "Сеанс 1 · кадр 4294967295\nUTC 1970-01-01T00:00:01.500Z\nВозраст 1500 мс · порог 1500 мс"
        "\n\nИстёк срок ожидания следующего принятого кадра. Причина на уровне оборудования неизвестна."
        "\n\nПроверка стенда. Проверьте отправку симулятора, адрес, сеанс и счётчики отказов приёма."));
    const auto back = visible(window, "screenButton")->mapToScene(QPointF(10, 10)).toPoint();
    QTest::mouseClick(&window, Qt::LeftButton, Qt::NoModifier, back);
    transfer(window);
    CHECK(!window.scene().rootObject()->property("diagnostics").toBool());
}

void trace()
{
    Source source;
    auto at = 0ms;
    const auto clock = [&] { return InputTime{} + at; };
    TripModel model(1, source.run, [&] { return UtcTime{} + at; });
    TripSnapshot expected{.session = 1};
    InputStats stats{};
    std::vector<Event> events, observed;
    const auto event = [&](EventType type, unsigned frame, auto facts) {
        events.push_back({source.run, events.size() + 1, 1, UtcTime{} + at, frame, type, facts});
    };
    model.onEvent([&](const Event &e) { observed.push_back(e); });

    PanelSourceStatus status{true, 0, {}};
    Presentation window([] { CHECK(false); }, clock);
    std::uint64_t publications = 0;
    window.presentedState = [&](const TripSnapshot &state, const InputStats &input,
                                const PanelSourceStatus &published) {
        CHECK(state == expected && input == stats && published.revision == publications);
        ++publications;
    };
    CHECK(window.start(model, status));
    window.show();
    CHECK(QTest::qWaitForWindowExposed(&window));
    auto previous = model.snapshot();
    InputStats previousStats{};
    InputLoop loop(source, model, clock, [&] {
        if (previous == model.snapshot() && previousStats == loop.stats())
            return;
        previous = model.snapshot();
        previousStats = loop.stats();
        ++status.revision;
        window.publish(model, previousStats, status);
    });
    auto *timer = loop.findChild<QTimer *>();
    CHECK(timer);
    timer->stop(); // Deliver ticks explicitly, never during a render or mouse action.

    const auto step = [&](Trigger trigger, bool publish = true) {
        const auto before = publications;
        if (trigger == Trigger::tick)
            CHECK(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection));
        if (trigger == Trigger::ready)
            loop.notify();
        QCoreApplication::sendPostedEvents(&loop, QEvent::MetaCall);
        CHECK(publications == before + publish);
        CHECK(model.snapshot() == expected && loop.stats() == stats);
        CHECK(model.lastAccepted() == stats.last_accepted);
        CHECK(observed.size() == events.size() && model.journal().size() == events.size());
        for (std::size_t i = 0; i < events.size(); ++i) {
            checkEvent(observed[i], events[i]);
            checkEvent(model.journal()[events.size() - 1 - i], events[i]);
        }
        // Compare the actual revisions and detached card rows between processes.
        const auto cards = window.scene().property("journalCards").toList();
        CHECK(cards.size() == qsizetype(events.size()));
        const auto rows = QJsonDocument::fromVariant(cards).toJson(QJsonDocument::Compact);
        const auto state = statusJson(model.snapshot(), loop.stats(), status);
        std::printf("[%lld,%d,%u,%u,%s,%s]\n", static_cast<long long>(at.count()),
                    int(trigger), source.pending, source.decoded, state.constData(), rows.constData());
    };
    const auto send = [&](const Unit &unit) {
        CHECK(!source.pending);
        const auto decoded = source.decoded;
        source.send(unit);
        step(Trigger::ready);
        CHECK(!source.pending && source.decoded == decoded + 1);
    };
    step(Trigger::ready, false);
    CHECK(publications == 1);
    expected = {1, Connection::live, Alarm::active, Alarm::active,
                UINT32_MAX, 0ms, 601, 60, -25, 480, 3100, 850, true, 1, {}};
    stats.last_accepted = clock();
    for (const auto type : {connected, doors_on, speed_on})
        event(type, UINT32_MAX, FrameFacts{601, 60, true});
    send(first);
    transfer(window);
    text(window, "speed", QStringLiteral("60,1"));
    text(window, "doors", QStringLiteral("Открыты"));
    text(window, "frame", QStringLiteral("4294967295"));
    text(window, "speedAlarm", QStringLiteral("!  Превышение скорости"));
    text(window, "doorsAlarm", QStringLiteral("!  Двери открыты в движении"));

    for (at = 25ms; at < 1500ms; at += 25ms) {
        expected.age = at;
        step(Trigger::tick);
        if (at == 250ms) {
            ++expected.rejected.duplicate;
            send(first);
        }
        if (at == 500ms) {
            ++expected.rejected.session;
            send({TelemetryInput{0, 2, 590, 60, 33, 512, 3000, 700, false},
                  "5047010000000000024e003c002102000bb802bc00029e3c"});
        }
    }
    at = 1499ms;
    expected.age = at;
    ++expected.rejected.range;
    send({TelemetryInput{0, 1, 1601, 60, 33, 512, 3000, 700, false},
          "50470100000000000641003c002102000bb802bc000192a8"});
    at = 1500ms;
    ++expected.rejected.crc;
    expected = {1, Connection::lost, Alarm::unconfirmed, Alarm::unconfirmed,
                UINT32_MAX, 1500ms, {}, {}, {}, {}, {}, {}, {}, 1, expected.rejected};
    event(lost, UINT32_MAX, LossFacts{1500ms, 1500ms});
    send({InputFailure::crc, "5047010000000000024e003c002102000bb802bc0001ae5e"});
    step(Trigger::tick, false);
    transfer(window);
    text(window, "status", QStringLiteral("Нет связи"));
    text(window, "speed", QStringLiteral("—"));
    text(window, "doors", QStringLiteral("—"));
    text(window, "speedAlarm", QStringLiteral("!  Превышение скорости · не подтверждено"));
    text(window, "doorsAlarm", QStringLiteral("!  Двери открыты в движении · не подтверждено"));
    lossCard(window);

    at = 1501ms;
    expected = {1, Connection::live, Alarm::inactive, Alarm::inactive,
                0, 0ms, 590, 60, 33, 512, 3000, 700, false, 2, expected.rejected};
    stats.last_accepted = clock();
    for (const auto type : {restored, doors_off, speed_off})
        event(type, 0, FrameFacts{590, 60, false});
    send(corrected);
    transfer(window);
    text(window, "status", QStringLiteral("На связи"));
    text(window, "speed", QStringLiteral("59,0"));
    text(window, "frame", QStringLiteral("0"));
    text(window, "doors", QStringLiteral("Закрыты"));
    text(window, "speedAlarm", QStringLiteral("✓  Превышение скорости"));
    text(window, "doorsAlarm", QStringLiteral("✓  Двери открыты в движении"));

    ++expected.rejected.duplicate;
    send(corrected);
    ++expected.rejected.old_or_ambiguous;
    send(first);
    ++expected.rejected.old_or_ambiguous;
    send({TelemetryInput{0x80000000u, 1, 590, 60, 33, 512, 3000, 700, false},
          "5047010080000000024e003c002102000bb802bc00014940"});
    ++expected.rejected.length;
    send({InputFailure::length, "5047"});
    ++expected.rejected.signature;
    send({InputFailure::signature, "5847010000000000024e003c002102000bb802bc0001ae5f"});
    ++expected.rejected.version;
    send({InputFailure::version, "5047020000000000024e003c002102000bb802bc0001ae5f"});
    ++expected.rejected.flags;
    send({InputFailure::flags, "5047010200000000024e003c002102000bb802bc0001ae5f"});

    const auto decoded = source.decoded;
    source.send(fresh);
    source.pollError = true;
    stats.fault = true;
    ++stats.failures;
    step(Trigger::ready);
    step(Trigger::ready, false);
    source.readStatus = ReadStatus::error_after_take;
    ++stats.failures;
    ++stats.discarded_error;
    step(Trigger::tick);
    stats.fault = false;
    step(Trigger::tick);
    CHECK(source.pending == 0 && source.decoded == decoded);

    for (int i = 0; i < 33; ++i)
        source.send(fresh);
    at += 1500ms;
    expected = {1, Connection::lost, Alarm::inactive, Alarm::inactive,
                0, 1500ms, {}, {}, {}, {}, {}, {}, {}, 2, expected.rejected};
    event(lost, 0, LossFacts{1500ms, 1500ms});
    source.readStatus = ReadStatus::error;
    stats.fault = true;
    ++stats.failures;
    step(Trigger::ready);
    step(Trigger::ready, false);
    CHECK(source.pending == 33);
    stats.discarded_pause = 32;
    step(Trigger::tick);
    CHECK(source.pending == 1 && source.decoded == decoded);
    stats.discarded_pause = 33;
    stats.fault = false;
    step(Trigger::continuation);
    CHECK(!source.pending && source.decoded == decoded);
    at += 1ms;
    stats.last_accepted = clock();
    expected = {1, Connection::live, Alarm::inactive, Alarm::inactive,
                42, 0ms, 590, 60, 33, 512, 3000, 700, false, 3, expected.rejected};
    event(restored, 42, FrameFacts{590, 60, false});
    send(fresh);
    transfer(window);
    text(window, "frame", QStringLiteral("42"));

    source.send(first);
    loop.notify();
    loop.stop();
    at += 2s;
    step(Trigger::ready, false);
    step(Trigger::tick, false);
    CHECK(source.pending == 1 && source.decoded == decoded + 1);
    window.stop();
}
} // namespace

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    trace();
}
