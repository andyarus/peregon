#include "input_loop.hpp"
#include "presentation.hpp"
#include "status_json.hpp"
#ifdef TEST_UDP
#include "status_server.hpp"
#include "udp_source.hpp"
#include <QDeadlineTimer>
#include <QNetworkProxy>
#include <QTcpSocket>
#include <QThread>
#include <QtEndian>
#endif

#include <QEvent>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQuickItem>
#include <QSGRendererInterface>
#include <QTest>

#include "source_fixture.hpp"

#include <functional>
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
    unsigned pending{}, attempts{};
    mutable unsigned polls{};
    int firstNumber{}, zeroNumber{74};
    bool stalled{};
    std::function<void()> beforeTake, beforeDecode;
    QJsonArray removed;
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
    void enqueue(unsigned number)
    {
        const unsigned speed = number == unsigned(zeroNumber) ? 0 : 420;
        const TelemetryInput frame{number, 1, speed, 60, -25, 480, 3100, 850, false};
#ifdef TEST_UDP
        auto wire = QByteArray::fromHex("50470100000000000000003cffe701e00c1c035200010000");
        qToBigEndian<quint32>(number, wire.data() + 4);
        qToBigEndian<quint16>(speed, wire.data() + 8);
        quint16 crc = 0xffff;
        for (int i = 0; i < 22; ++i) {
            crc ^= quint8(wire[i]) << 8;
            for (int bit = 0; bit < 8; ++bit)
                crc = quint16((crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0));
        }
        qToBigEndian(crc, wire.data() + 22);
        const auto hex = wire.toHex();
        send({frame, hex.constData()});
#else
        send({frame, nullptr});
#endif
    }

    InputTime openedAt() const override { return endpoint.openedAt(); }
    QueueState poll() const override
    {
        ++polls;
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
        ++attempts;
        if (beforeTake)
            beforeTake();
        const auto status = stalled ? ReadStatus::error : std::exchange(readStatus, ReadStatus::taken);
        if (status != ReadStatus::error) {
            CHECK(pending && endpoint.take() == ReadStatus::taken);
            --pending;
            if (firstNumber) {
                // Read the actual removed unit for the test only. Count the
                // dispatcher's calls to Source::decode independently.
                const auto sample = endpoint.decode();
                const auto *frame = std::get_if<TelemetryInput>(&sample);
                const int number = firstNumber + int(removed.size());
                CHECK(frame && frame->frame_number == number);
                CHECK(frame->speed_tenths_kmh == (number == zeroNumber ? 0 : 420));
                removed.append(number);
            }
        }
        return status;
    }
    Sample decode() const override
    {
        if (beforeDecode)
            beforeDecode();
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

QQuickItem *visual(QQuickItem *item, const QString &name)
{
    if (item->objectName() == name)
        return item;
    for (auto *child : item->childItems())
        if (auto *found = visual(child, name))
            return found;
    return nullptr;
}

enum class Case { ordinary, boundary, waitingFault, liveFault, stopFault, take, decode, accepted };

struct Diagnostics {
    std::function<void(const QByteArray &, const QByteArray &)> publish, verify;
};

void trace(Case test, milliseconds delay = 0ms, const Diagnostics &http = {})
{
    Source source;
    auto at = 0ms;
    const auto clock = [&] { return InputTime{} + at; };
    TripModel model(1, source.run, [&] { return UtcTime{} + at; });
    TripSnapshot expected{.session = 1};
    InputStats stats{};
    std::vector<Event> events, observed;
    // Scripted pairs and events form the oracle, independent of TripModel.
    int gaps = 0, outages = 0, recoveries = 0;
    QJsonValue lostFrame, restoredFrame, lastOutage;
    QJsonArray intervals;
    const auto pair = [&](int skipped, int elapsed) {
        gaps += skipped;
        intervals.append(elapsed);
    };
    const auto event = [&](EventType type, unsigned frame, auto facts) {
        events.push_back({source.run, events.size() + 1, 1, UtcTime{} + at, frame, type, facts});
        if (type == lost) {
            ++outages;
            lostFrame = qint64(frame);
        } else if (type == restored) {
            ++recoveries;
            restoredFrame = qint64(frame);
            CHECK(!intervals.isEmpty());
            lastOutage = intervals.last().toInt() - 1500;
        }
    };
    model.onEvent([&](const Event &e) { observed.push_back(e); });

    PanelSourceStatus status{true, 0, {}};
    Presentation window([] { CHECK(false); }, clock);
    QByteArray json, full;
    std::uint64_t publications = 0;
    window.presentedState = [&](const TripSnapshot &state, const InputStats &input,
                                const PanelSourceStatus &published) {
        CHECK(state == expected && input == stats && published.revision == publications);
        json = statusJson(state, input, published);
        full = qualityJson(json, published.quality);
        if (http.publish)
            http.publish(json, full);
        ++publications;
    };
    CHECK(window.start(model, status));
    window.show();
    CHECK(QTest::qWaitForWindowExposed(&window));
    auto previous = model.snapshot();
    InputStats previousStats{};
    unsigned turns = 0;
    InputLoop loop(source, model, clock, [&] {
        ++turns;
        if (previous == model.snapshot() && previousStats == loop.stats())
            return;
        previous = model.snapshot();
        previousStats = loop.stats();
        ++status.revision;
        status.quality = model.quality();
        window.publish(model, previousStats, status);
    });
    auto *timer = loop.findChild<QTimer *>();
    CHECK(timer && timer->interval() == 25);
    timer->stop(); // Deliver ticks explicitly, never during a render or mouse action.

    const auto step = [&](Trigger trigger, bool publish = true) {
        const auto before = publications;
        const auto shown = window.transfers();
        if (trigger == Trigger::tick)
            CHECK(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection));
        if (trigger == Trigger::ready)
            loop.notify();
        QCoreApplication::sendPostedEvents(&loop, QEvent::MetaCall);
        CHECK(publications == before + publish && window.transfers() == shown);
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
        const auto state = QJsonDocument::fromJson(json).object();
        // These short traces have at most two intervals, in nondecreasing order.
        const auto minimum = intervals.isEmpty() ? QJsonValue{} : intervals.first();
        const auto last = intervals.isEmpty() ? QJsonValue{} : intervals.last();
        const QJsonObject quality{
            {"gaps", gaps}, {"gaps_saturated", false}, {"intervals", int(intervals.size())},
            {"min_ms", minimum}, {"max_ms", last}, {"last_ms", last}, {"recent_ms", intervals},
            {"outages", outages}, {"recoveries", recoveries}, {"last_outage_ms", lastOutage},
            {"last_lost_frame", lostFrame}, {"last_restored_frame", restoredFrame}};
        auto projected = QJsonDocument::fromJson(full).object();
        CHECK(projected.take("quality").toObject() == quality);
        CHECK(projected == state);
        CHECK(state.value("revision").toInteger(-1) == qint64(status.revision));
        CHECK(state.value("input_fault") == QJsonValue(stats.fault));
        CHECK(state.value("source_errors").toInteger(-1) == qint64(stats.failures));
        CHECK(state.value("discarded_after_pause").toInteger(-1) == qint64(stats.discarded_pause));
        CHECK(state.value("discarded_after_error").toInteger(-1) == qint64(stats.discarded_error));
        CHECK(state.value("accepted_frames").toInteger(-1) == qint64(expected.accepted_frames));
        CHECK(state.value("frame") == (expected.frame_number
              ? QJsonValue(qint64(*expected.frame_number)) : QJsonValue(QJsonValue::Null)));
        CHECK(state.value("age_ms") == (expected.age
              ? QJsonValue(qint64(expected.age->count())) : QJsonValue(QJsonValue::Null)));
        CHECK(state.value("connection").toString() == (expected.connection == Connection::live
              ? "live" : expected.connection == Connection::lost ? "lost" : "waiting"));
        if (expected.speed_tenths_kmh)
            CHECK(state.value("readings").toObject().value("speed_tenths_kmh").toInteger(-1)
                  == *expected.speed_tenths_kmh);
        else
            CHECK(state.value("readings").isNull());
        if (http.verify)
            http.verify(json, full);
        const auto removed = QJsonDocument(source.removed).toJson(QJsonDocument::Compact);
        std::printf("[%lld,%d,%u,%u,%u,%u,%s,%s,%s]\n", static_cast<long long>(at.count()),
                    int(trigger), source.pending, source.decoded, source.polls, source.attempts,
                    removed.constData(), full.constData(), rows.constData());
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
    auto *root = window.scene().rootObject();
    const auto diagnostics = [&] {
        const auto point = visible(window, "screenButton")->mapToScene(QPointF(10, 10)).toPoint();
        QTest::mouseClick(&window, Qt::LeftButton, Qt::NoModifier, point);
        CHECK(root->property("diagnostics").toBool());
        auto *pane = visible(window, "counters");
        CHECK(pane->setProperty("scrollY", pane->property("maxY")));
    };
    const auto label = [&](const QString &name, const QString &value) {
        auto *item = visual(root, name);
        CHECK(item && item->isVisible());
        const auto actual = item->property("text").toString();
        if (actual != value)
            qCritical() << name << "expected" << value << "got" << actual;
        CHECK(actual == value);
    };
    const auto counters = [&] {
        label("serviceВход", stats.fault ? "Вход: Сбой операций" : "Вход: Работает");
        label("counterПосле паузы", QString::number(stats.discarded_pause));
        label("counterСбои входа", QString::number(stats.failures));
        label("counterПосле ошибки", QString::number(stats.discarded_error));
    };
    if (test != Case::ordinary && test != Case::boundary) {
        const bool waiting = test == Case::waitingFault;
        source.firstNumber = waiting ? 42 : 41;
        source.zeroNumber = 42;
        QQuickView reference;
        CHECK(load_panel(reference, expected, stats, status));
        reference.resize(window.size());
        reference.create();
        reference.rootObject()->setSize(window.size());
        // Compare the instrument and alarm glyphs after the real backing-store flush.
        const auto instruments = [](const QImage &image) {
            CHECK(image.size() == QSize(1280, 720) && image.devicePixelRatio() == 1);
            return image.copy(0, 90, 1280, 344).convertToFormat(QImage::Format_Grayscale8);
        };
        QImage displayed;
        window.transferred = [&](InputTime shown, const QImage &pixels) {
            CHECK(shown == clock());
            displayed = instruments(pixels);
            text(window, "status", expected.connection == Connection::live ? "На связи"
                 : expected.connection == Connection::lost ? "Нет связи" : "Ожидание данных");
            text(window, "frame", expected.frame_number ? QString::number(*expected.frame_number) : "—");
            text(window, "speed", !expected.speed_tenths_kmh ? "—"
                 : *expected.speed_tenths_kmh == 0 ? "0,0" : "42,0");
            const auto age = QStringLiteral("Возраст %1 мс").arg(expected.age
                ? QString::number(expected.age->count()) : "—");
            bool found = false;
            for (auto *label : visible(window, "session")->parentItem()->childItems())
                if (label->isVisible() && label->property("text").toString() == age)
                    found = true;
            CHECK(found);
            CHECK(visible(window, "sourceStatus")->property("text").toString()
                  .contains("Сбой операций входа") == stats.fault);
        };
        const auto draw = [&] {
            displayed = {};
            transfer(window);
            update_panel(reference, expected, stats, status);
            const auto target = instruments(reference.grabWindow());
            CHECK(displayed.size() == target.size());
            // Allow small antialiasing differences along the glyph contours.
            for (int y = 0; y < target.height(); ++y) {
                const auto *actual = displayed.constScanLine(y);
                const auto *wanted = target.constScanLine(y);
                for (int x = 0; x < target.width(); ++x)
                    CHECK(qAbs(actual[x] - wanted[x]) <= 32);
            }
            if (root->property("diagnostics").toBool())
                counters();
        };
        const auto expire = [&](milliseconds age) {
            expected = {1, Connection::lost, Alarm::inactive, Alarm::inactive,
                        expected.frame_number, age, {}, {}, {}, {}, {}, {}, {}, expected.accepted_frames, {}};
            event(lost, *expected.frame_number, LossFacts{age, 1500ms});
        };
        unsigned accepted = 0;
        const auto pause = [&] {
            CHECK(at == 100ms && publications == 2 && source.attempts == 2);
            CHECK(source.pending == unsigned(test == Case::take));
            at += delay;
            if (delay >= 1500ms)
                expire(test == Case::take ? at : delay);
        };
        model.onAccepted([&](std::uint32_t n, InputTime read) {
            CHECK(n == expected.frame_number && read == stats.last_accepted);
            ++accepted;
            CHECK(accepted == expected.accepted_frames);
            if (n == 42 && test == Case::accepted)
                pause();
        });
        const auto receive = [&](unsigned n, EventType type) {
            expected = {1, Connection::live, Alarm::inactive, Alarm::inactive,
                        n, 0ms, 420, 60, -25, 480, 3100, 850, false, accepted + 1, {}};
            stats.last_accepted = clock();
            if (type == restored) {
                if (test == Case::liveFault || test == Case::take)
                    pair(1, test == Case::liveFault ? 1626 : 1601); // 41 to 43
                else
                    pair(0, delay == 2100ms ? 2101 : 1501); // 42 to 43
            }
            event(type, n, FrameFacts{420, 60, false});
            source.enqueue(n);
            step(Trigger::ready);
            CHECK(!source.pending && source.decoded == accepted && source.removed.last().toInt() == int(n));
            draw();
        };
        if (!waiting)
            receive(41, connected);
        source.enqueue(42);
        if (test == Case::waitingFault || test == Case::liveFault || test == Case::stopFault) {
            source.stalled = stats.fault = true;
            const auto polls = source.polls;
            const auto attempts = source.attempts;
            for (int i = 0; i <= 64; ++i) {
                at = i * 25ms;
                if (!waiting) {
                    expected.age = at;
                    if (at == 1500ms)
                        expire(at);
                }
                ++stats.failures;
                step(i ? Trigger::tick : Trigger::ready);
                const auto before = turns;
                for (int j = 0; j < 8; ++j) {
                    loop.notify();
                    QCoreApplication::sendPostedEvents(&loop, QEvent::MetaCall);
                }
                CHECK(turns == before && source.polls == polls + stats.failures);
                CHECK(source.attempts == attempts + stats.failures && source.decoded == accepted);
                CHECK(source.pending == 1 && source.endpoint.poll() == QueueState::available);
                if (i == 0 || i == 59 || i == 60 || i == 64)
                    draw();
                if (i == 0)
                    diagnostics();
            }
            at += 25ms;
            if (test == Case::stopFault) {
                // Leave a retry queued. Closing must cancel it even with input still pending.
                const auto before = turns;
                CHECK(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection));
                window.allowClose = [&] { loop.stop(); return true; };
                CHECK(window.close() && !window.isVisible());
                window.allowClose = {};
                step(Trigger::ready, false);
                step(Trigger::tick, false);
                CHECK(turns == before && source.pending && source.endpoint.poll() == QueueState::available);
            } else {
                source.stalled = stats.fault = false;
                if (!waiting)
                    expected.age = at;
                ++stats.discarded_error;
                step(Trigger::tick);
                CHECK(source.polls == polls + stats.failures + 2 && source.decoded == accepted);
                draw();
            }
        } else {
            at = 100ms;
            if (test == Case::take) {
                source.beforeTake = pause;
                ++stats.discarded_pause;
            } else {
                if (test == Case::decode)
                    source.beforeDecode = pause;
                expected = {1, Connection::live, Alarm::inactive, Alarm::inactive,
                            42, delay, 0, 60, -25, 480, 3100, 850, false, 2, {}};
                stats.last_accepted = clock();
                pair(0, 100);
            }
            step(Trigger::ready);
            source.beforeTake = {};
            source.beforeDecode = {};
            CHECK(at == 100ms + delay && accepted == expected.accepted_frames && source.decoded == accepted);
            draw();
            if (delay == 1499ms) {
                at += 1ms;
                expire(1500ms);
                step(Trigger::tick);
                draw();
            }
        }
        if (test != Case::stopFault) {
            CHECK(!source.pending && source.removed.last().toInt() == 42);
            CHECK(source.endpoint.poll() == QueueState::empty);
            at += 1ms;
            receive(43, waiting ? connected : restored);
        }
        window.transferred = {};
        model.onAccepted({});
        loop.stop();
        window.stop();
        return;
    }

    if (test == Case::boundary) {
        // T-03. Fail the size check at the adapter boundary, before the
        // final unit can be consumed. No ready notification after the pause.
        source.firstNumber = 41;
        std::vector<std::uint32_t> accepted;
        model.onAccepted([&](std::uint32_t n, InputTime read) {
            CHECK(read == clock() && (n == 41 || n == 75));
            accepted.push_back(n);
        });
        diagnostics();
        window.transferred = [&](InputTime read, const QImage &) {
            if (read < InputTime{} + 2100ms || accepted.size() == 2)
                return;
            text(window, "status", "Нет связи");
            text(window, "frame", "41");
            text(window, "speed", "—");
            text(window, "doors", "—");
        };
        const auto checkLoss = [&] {
            transfer(window);
            counters();
            CHECK(source.decoded == 1 && accepted.size() == 1 && accepted.front() == 41);
        };

        expected = {1, Connection::live, Alarm::inactive, Alarm::inactive,
                    41, 0ms, 420, 60, -25, 480, 3100, 850, false, 1, {}};
        stats.last_accepted = clock();
        event(connected, 41, FrameFacts{420, 60, false});
        source.enqueue(41);
        step(Trigger::ready);
        transfer(window);
        text(window, "speed", "42,0");
        CHECK(!source.pending && source.attempts == 1 && source.decoded == 1);
        for (unsigned n = 42; n <= 74; ++n)
            source.enqueue(n);
        at = 2100ms;
        expected = {1, Connection::lost, Alarm::inactive, Alarm::inactive,
                    41, at, {}, {}, {}, {}, {}, {}, {}, 1, {}};
        event(lost, 41, LossFacts{at, 1500ms});
        stats.discarded_pause = 32;
        step(Trigger::tick);
        CHECK(source.pending == 1 && source.removed.size() == 33 && source.attempts == 33);
        CHECK(source.endpoint.poll() == QueueState::available);
        const auto polls = source.polls;
        checkLoss();

        source.readStatus = ReadStatus::error;
        stats.fault = true;
        ++stats.failures;
        step(Trigger::continuation);
        CHECK(source.pending == 1 && source.removed.size() == 33 && source.attempts == 34);
        CHECK(source.endpoint.poll() == QueueState::available);
        checkLoss();
        // Flush any erroneous immediate retry without sending a notification.
        QCoreApplication::sendPostedEvents(&loop, QEvent::MetaCall);
        CHECK(source.polls == polls + 1 && source.attempts == 34);
        CHECK(loop.stats() == stats && model.snapshot() == expected);

        at += 25ms;
        expected.age = at;
        ++stats.discarded_pause;
        stats.fault = false;
        step(Trigger::tick);
        CHECK(source.polls == polls + 3 && source.attempts == 35 && !source.pending);
        CHECK(source.removed.size() == 34 && source.removed.last().toInt() == 74);
        CHECK(source.endpoint.poll() == QueueState::empty);
        checkLoss();

        at += 1ms;
        expected = {1, Connection::live, Alarm::inactive, Alarm::inactive,
                    75, 0ms, 420, 60, -25, 480, 3100, 850, false, 2, {}};
        stats.last_accepted = clock();
        pair(33, 2126);
        event(restored, 75, FrameFacts{420, 60, false});
        source.enqueue(75);
        step(Trigger::ready);
        CHECK(source.decoded == 2 && !source.pending && source.removed.last().toInt() == 75);
        CHECK(accepted.size() == 2 && accepted.back() == 75);
        transfer(window);
        text(window, "status", "На связи");
        text(window, "speed", "42,0");
        text(window, "frame", "75");
        const auto toggle = visible(window, "toggleJournal")->mapToScene(QPointF(10, 10));
        QTest::mouseClick(&window, Qt::LeftButton, Qt::NoModifier, toggle.toPoint());
        transfer(window);
        CHECK(!root->property("journalOpen").toBool());
        // Only 41 at 0 ms and 75 at 2126 ms were accepted. Neither the drain
        // nor the failed read of 74 may move the interval or recovery baseline.
        label("diagnosticsTitle", "Текущий запуск · ревизия 5");
        label("qualityGaps", "33");
        label("qualityIntervals", "1");
        label("qualityWindow", "1 / 32");
        label("qualityMin", "2126");
        label("qualityMax", "2126");
        label("qualityLast", "2126");
        label("qualityOutages", "1");
        label("qualityRecoveries", "1");
        label("qualityLostFrame", "41");
        label("qualityRestoredFrame", "75");
        label("qualityLastOutage", "626");
        auto *bar = visual(root, "qualityBar0");
        CHECK(bar && bar->isVisible() && bar->property("sample").toString() == "2126");
        CHECK(!visual(root, "qualityBar1"));
        window.transferred = {};
        model.onAccepted({});
        loop.stop();
        window.stop();
        return;
    }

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
    text(window, "speedAlarm", QStringLiteral("!  Превышение скорости · Данные устарели"));
    text(window, "doorsAlarm", QStringLiteral("!  Двери открыты в движении · Данные устарели"));
    lossCard(window);

    at = 1501ms;
    expected = {1, Connection::live, Alarm::inactive, Alarm::inactive,
                0, 0ms, 590, 60, 33, 512, 3000, 700, false, 2, expected.rejected};
    stats.last_accepted = clock();
    pair(0, 1501);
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
    pair(41, 1501);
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
#ifdef TEST_UDP
// A separate pass keeps the two stage A traces free of background services.
void faultWithHttp()
{
    quint16 port = 0;
    StatusServer server(0);
    QObject::connect(&server, &StatusServer::listening, &server, [&](quint16 bound, const QString &error) {
        CHECK(error.isEmpty());
        port = bound;
    });
    server.start();
    CHECK(QTest::qWaitFor([&] { return port != 0; }, 5000));
    int replies = 0, faults = 0;
    const auto get = [&](const QByteArray &resource, const QByteArray &expected) {
        QTcpSocket client;
        client.setProxy(QNetworkProxy{QNetworkProxy::NoProxy});
        client.connectToHost(QHostAddress::LocalHost, port);
        const auto request = "GET /api/v1/" + resource + " HTTP/1.1\r\nHost: localhost\r\n\r\n";
        CHECK(client.write(request) == request.size());
        CHECK(QTest::qWaitFor([&] { return client.state() == QAbstractSocket::UnconnectedState; }, 5000));
        const auto response = client.readAll();
        const auto end = response.indexOf("\r\n\r\n");
        if (!response.startsWith("HTTP/1.1 200 OK\r\n"))
            qCritical() << resource << response.left(response.indexOf("\r\n"));
        CHECK(end > 0 && response.startsWith("HTTP/1.1 200 OK\r\n"));
        CHECK(response.contains("\r\nContent-Type: application/json\r\n"));
        CHECK(response.mid(end + 4) == expected);
    };
    const Diagnostics http{
        [&](const QByteArray &body, const QByteArray &full) { server.publish(body, full); },
        [&](const QByteArray &expected, const QByteArray &full) {
            get("status", expected);
            get("quality", full);
            ++replies;
            if (QJsonDocument::fromJson(expected).object().value("input_fault").toBool())
                ++faults;
        }};
    trace(Case::waitingFault, 0ms, http);
    trace(Case::liveFault, 0ms, http);
    server.stop();
    CHECK(server.wait(5000));
    CHECK(faults == 130 && replies == 137);
    std::printf("PASS http replies=%d faults=%d\n", replies, faults);
}
#endif
} // namespace

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
#ifdef TEST_UDP
    if (argc == 2 && QByteArray(argv[1]) == "--http") {
        faultWithHttp();
        return 0;
    }
#endif
    CHECK(argc == 1);
    trace(Case::ordinary);
    trace(Case::boundary);
    trace(Case::waitingFault);
    trace(Case::liveFault);
    trace(Case::take, 1500ms);
    for (const auto delay : {1499ms, 1500ms, 2100ms}) {
        trace(Case::decode, delay);
        trace(Case::accepted, delay);
    }
    trace(Case::stopFault);
}
