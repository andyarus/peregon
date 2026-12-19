#include "input_loop.hpp"
#include "presentation.hpp"
#include "udp_source.hpp"

#include <QDeadlineTimer>
#include <QEvent>
#include <QGuiApplication>
#include <QQuickItem>
#include <QSGRendererInterface>
#include <QTest>
#include <QThread>
#include <QtEndian>

#include "source_fixture.hpp"

#include <algorithm>
#include <initializer_list>
#include <vector>

namespace {
using namespace fixture;
using namespace std::chrono_literals;
using std::chrono::milliseconds;
using enum EventType;
using enum Alarm;

struct Frame {
    quint32 number;
    quint16 speed;
    quint16 limit{60};
    bool open{};
    qint16 effort{-25};
    quint16 pressure{480}, voltage{3100}, distance{850};
};

// Sender independent of the C11 decoder.
QByteArray encode(Frame f, quint16 session, bool corrupt)
{
    QByteArray bytes(24, '\0');
    auto *p = bytes.data();
    p[0] = 'P';
    p[1] = 'G';
    p[2] = 1;
    p[3] = char(f.open);
    qToBigEndian(f.number, p + 4);
    qToBigEndian(f.speed, p + 8);
    qToBigEndian(f.limit, p + 10);
    qToBigEndian(f.effort, p + 12);
    qToBigEndian(f.pressure, p + 14);
    qToBigEndian(f.voltage, p + 16);
    qToBigEndian(f.distance, p + 18);
    qToBigEndian(session, p + 20);
    quint16 crc = 0xffff;
    for (int i = 0; i < 22; ++i) {
        crc ^= quint8(p[i]) << 8;
        for (int bit = 0; bit < 8; ++bit)
            crc = quint16((crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0));
    }
    qToBigEndian(quint16(crc ^ int(corrupt)), p + 22);
    return bytes;
}

QQuickItem *findVisible(QQuickItem *root, const QString &name, const QString &label = {})
{
    if (!root->isVisible())
        return nullptr;
    if (name.isEmpty() ? root->property("text").toString() == label : root->objectName() == name)
        return root;
    for (auto *child : root->childItems())
        if (auto *found = findVisible(child, name, label))
            return found;
    return nullptr;
}

QString alarmText(Alarm alarm, const QString &title)
{
    return (alarm == inactive ? QStringLiteral("✓  ") : QStringLiteral("!  ")) + title
        + (alarm == unconfirmed ? QStringLiteral(" · не подтверждено") : QString{});
}

// Only the instrument and alarm area in the 1280 x 720 bench geometry.
// Compare glyphs rather than backing-store padding or antialiasing shades.
QImage instruments(const QImage &image)
{
    CHECK(image.size() == QSize(1280, 720) && image.devicePixelRatio() == 1);
    return image.copy(0, 90, 1280, 344).convertToFormat(QImage::Format_RGB32)
        .convertToFormat(QImage::Format_Mono, Qt::ThresholdDither);
}

struct Bench {
    static constexpr quint16 session = 2;
    static constexpr RunId run{34};
    milliseconds now{};
    InputTime clock() const { return InputTime{} + now; }
    TripModel model{session, run, [this] { return UtcTime{} + now; }};
    UdpSource udp{0, [this] { return clock(); }};
    QUdpSocket sender;
    PanelSourceStatus status{true, udp.port(), {}};
    Presentation window{[] { CHECK(false); }, [this] { return clock(); }};
    QQuickView reference;
    QImage displayed;
    TripSnapshot expected{.session = session};
    std::deque<Event> events;
    std::vector<quint32> accepted, observed;
    TripSnapshot published{.session = session};
    unsigned turns{};
    InputLoop loop{udp, model, [this] { return clock(); }, [this] {
        ++turns;
        if (published != model.snapshot()) {
            published = model.snapshot();
            ++status.revision;
            window.publish(model, loop.stats(), status);
        }
    }};
    QTimer *timer{loop.findChild<QTimer *>()};

    Bench()
    {
        CHECK(udp.isOpen() && timer && timer->interval() == 25);
        CHECK(sender.bind(QHostAddress::LocalHost, 0, QUdpSocket::DontShareAddress));
        // Drive the real timeout slot and the posted continuations separately.
        timer->stop();
        QCoreApplication::sendPostedEvents(&loop, QEvent::MetaCall);
        CHECK(turns == 1 && model.snapshot() == expected && model.journal().empty());
        model.onAccepted([this](quint32 number, InputTime read) {
            CHECK(read == clock());
            observed.push_back(number);
        });
        CHECK(load_panel(reference, expected, {}, status));
        reference.resize(window.size());
        reference.create();
        reference.rootObject()->setSize(window.size());
        CHECK(window.start(model, status));
        window.show();
        CHECK(QTest::qWaitForWindowExposed(&window));
        window.transferred = [this](InputTime at, const QImage &pixels) {
            CHECK(at == clock());
            displayed = instruments(pixels);
            labels();
        };
        draw();
    }

    ~Bench() { loop.stop(); window.stop(); }

    QQuickItem *root() { return window.scene().rootObject(); }

    void text(const QString &name, const QString &value)
    {
        auto *item = findVisible(root(), name, value);
        if (!item || item->property("text").toString() != value) {
            qCritical() << name << "expected" << value << "got"
                        << (item ? item->property("text") : QVariant{});
            CHECK(false);
        }
    }

    void labels()
    {
        const auto &s = expected;
        const auto dash = QStringLiteral("—");
        const auto value = [&](auto v) { return v ? QString::number(*v) : dash; };
        text("status", s.connection == Connection::live ? "На связи"
                       : s.connection == Connection::lost ? "Нет связи" : "Ожидание данных");
        text("session", "Сеанс 2");
        text("frame", value(s.frame_number));
        text({}, QStringLiteral("Возраст %1 мс").arg(s.age ? QString::number(s.age->count()) : dash));
        const auto speed = s.speed_tenths_kmh;
        text("speed", speed ? QStringLiteral("%1,%2").arg(*speed / 10).arg(*speed % 10) : dash);
        text("limit", QStringLiteral("Лимит  %1  км/ч").arg(value(s.speed_limit_kmh)));
        text("pressure", value(s.pressure_kpa) + "  кПа");
        text("voltage", value(s.voltage_v) + "  В");
        text("distance", value(s.distance_m) + "  м");
        const auto effort = s.effort_percent;
        text("effort", !effort ? dash : *effort < 0 ? QStringLiteral("Торможение %1 %").arg(-*effort)
                       : *effort > 0 ? QStringLiteral("Тяга %1 %").arg(*effort) : QStringLiteral("Выбег"));
        text("doors", !s.doors_open ? dash : *s.doors_open ? QStringLiteral("Открыты") : QStringLiteral("Закрыты"));
        text("doorsAlarm", alarmText(s.doors_alarm, "Двери открыты в движении"));
        text("speedAlarm", alarmText(s.speed_alarm, "Превышение скорости"));

        const bool details = root()->property("diagnostics").toBool();
        if (details) {
            text("diagnosticsTitle", QStringLiteral("Текущий запуск · ревизия %1").arg(status.revision));
            text("accepted", QStringLiteral("Принято кадров: %1").arg(s.accepted_frames));
        }
        static constexpr const char *titles[]{"Подключение", "Потеря связи", "Связь восстановлена",
            "Двери открыты в движении", "Тревога дверей снята", "Превышение скорости", "Скорость в норме"};
        for (int i = 0; i < (details ? 3 : 4) && i < int(events.size()); ++i) {
            const auto &e = events[i];
            const auto title = QString::fromUtf8(titles[int(e.type)]);
            if (details)
                text(QStringLiteral("diagnosticEvent%1").arg(i),
                     QStringLiteral("#%1 %2").arg(e.sequence).arg(title));
            else
                text(QStringLiteral("summaryEvent%1").arg(i),
                     QStringLiteral("#%1\n%2\nкадр %3").arg(e.sequence).arg(title).arg(e.frame_number));
        }
    }

    void draw()
    {
        const auto before = window.transfers();
        QEvent update(QEvent::UpdateRequest);
        QCoreApplication::sendEvent(&window, &update);
        CHECK(window.transfers() == before + 1);
        // The reference receives only the explicitly expected values, never a model snapshot.
        update_panel(reference, expected, {}, status);
        reference.rootObject()->setProperty("dayTheme", root()->property("dayTheme"));
        CHECK(displayed == instruments(reference.grabWindow()));
    }

    void controls()
    {
        const auto revision = status.revision;
        auto click = [&](const QString &name) {
            auto *button = findVisible(root(), name);
            CHECK(button);
            QTest::mouseClick(&window, Qt::LeftButton, Qt::NoModifier,
                              button->mapToScene(QPointF(10, 10)).toPoint());
            draw();
            CHECK(status.revision == revision && model.snapshot() == expected);
            CHECK(model.journal().size() == events.size());
        };
        click("themeButton");
        CHECK(root()->property("dayTheme").toBool());
        click("screenButton");
        CHECK(root()->property("diagnostics").toBool() && findVisible(root(), "journal"));
        click("themeButton");
        CHECK(!root()->property("dayTheme").toBool());
        click("screenButton");
        CHECK(!root()->property("diagnostics").toBool());
    }

    void send(Frame f, quint16 id = session, bool corrupt = false)
    {
        CHECK(sender.writeDatagram(encode(f, id, corrupt), QHostAddress::LocalHost, udp.port()) == 24);
        QDeadlineTimer deadline(2000);
        while (udp.poll() == QueueState::empty) {
            CHECK(!deadline.hasExpired());
            QThread::yieldCurrentThread();
        }
        CHECK(udp.poll() == QueueState::available);
    }

    void turn(Trigger trigger, bool more = false)
    {
        const auto count = turns;
        const auto before = window.transfers();
        if (trigger == Trigger::ready)
            loop.notify();
        if (trigger == Trigger::tick)
            CHECK(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection));
        // Continuations must have posted themselves. No readyRead connection or timer.
        QCoreApplication::sendPostedEvents(&loop, QEvent::MetaCall);
        CHECK(turns == count + 1 && window.transfers() == before);
        CHECK(udp.poll() == (more ? QueueState::available : QueueState::empty));
        CHECK(model.snapshot() == expected && published == expected && observed == accepted);
        InputStats stats{};
        if (expected.age)
            stats.last_accepted = clock() - *expected.age;
        CHECK(loop.stats() == stats && model.lastAccepted() == stats.last_accepted);
        CHECK(model.journal().size() == events.size());
        for (std::size_t i = 0; i < events.size(); ++i)
            checkEvent(model.journal()[i], events[i]);
    }

    void ticks(milliseconds interval)
    {
        for (; interval > 0ms; interval -= 25ms) {
            now += 25ms;
            expected.age.value() += 25ms;
            if (expected.age == 1500ms) {
                const auto stale = [](Alarm a) { return a == active ? unconfirmed : inactive; };
                expected = {session, Connection::lost, stale(expected.doors_alarm),
                            stale(expected.speed_alarm), expected.frame_number, 1500ms,
                            {}, {}, {}, {}, {}, {}, {}, expected.accepted_frames, expected.rejected};
                events.push_front({run, events.size() + 1, session, UtcTime{} + now,
                                   *expected.frame_number, lost, LossFacts{1500ms, 1500ms}});
            }
            turn(Trigger::tick);
        }
    }

    void plan(Frame f, Alarm doors, Alarm speed, std::initializer_list<EventType> transitions)
    {
        accepted.push_back(f.number);
        expected = {session, Connection::live, doors, speed, f.number, 0ms, f.speed, f.limit,
                    f.effort, f.pressure, f.voltage, f.distance, f.open, accepted.size(), expected.rejected};
        for (auto type : transitions)
            events.push_front({run, events.size() + 1, session, UtcTime{} + now, f.number, type,
                               FrameFacts{f.speed, f.limit, f.open}});
    }

    void accept(Frame f, Alarm doors, Alarm speed, std::initializer_list<EventType> transitions)
    {
        if (expected.age)
            ticks(100ms);
        send(f);
        plan(f, doors, speed, transitions);
        turn(Trigger::ready);
        draw();
    }

    void reject(Frame f, std::uint64_t RejectionCounters::*reason, quint16 id = session)
    {
        if (expected.age)
            ticks(100ms);
        send(f, id);
        ++(expected.rejected.*reason);
        turn(Trigger::ready);
        draw();
    }
};

void readings()
{
    Bench b;
    b.reject({99, 610, 60, true}, &RejectionCounters::session, 1);
    b.accept({0, 725, 80}, inactive, inactive, {connected});
    b.accept({1, 523, 60, false, 25}, inactive, inactive, {});
    b.accept({2, 748, 80, true, -30, 515, 3201, 750}, active, inactive, {doors_on});
    b.accept({3, 523, 60, false, 25}, inactive, inactive, {doors_off});
    b.accept({4, 0, 60, true, 0}, inactive, inactive, {});
    b.accept({5, 1, 60, true}, active, inactive, {doors_on});
    b.accept({6, 0, 60, true}, inactive, inactive, {doors_off});
    b.accept({7, 600}, inactive, inactive, {});
    b.accept({8, 601}, inactive, active, {speed_on});
    b.accept({9, 600}, inactive, active, {});
    b.accept({10, 590}, inactive, inactive, {speed_off});
    b.accept({11, 610, 60, true}, active, active, {doors_on, speed_on});
    b.accept({12, 590}, inactive, inactive, {doors_off, speed_off});
}

void order()
{
    Bench b;
    b.accept({UINT32_MAX - 1, 420}, inactive, inactive, {connected});
    b.accept({0, 725, 80}, inactive, inactive, {});
    b.reject({0, 0}, &RejectionCounters::duplicate);
    b.reject({UINT32_MAX, 610, 60, true}, &RejectionCounters::old_or_ambiguous);
    b.accept({1, 0}, inactive, inactive, {});
}

void alarms(bool outage)
{
    Bench b;
    b.accept({40, 590}, inactive, inactive, {connected});
    b.accept({41, 601}, inactive, active, {speed_on});
    if (outage) {
        b.ticks(1500ms);
        b.draw();
        b.accept({42, 601, 61}, inactive, active, {restored});
    } else {
        b.accept({42, 601, 61}, inactive, active, {});
    }
    b.accept({43, 600, 61}, inactive, inactive, {speed_off});
    b.accept({44, 610}, inactive, active, {speed_on});
    b.accept({45, 610, 60, true}, active, active, {doors_on});
    if (outage) {
        b.ticks(1500ms);
        b.draw();
        b.accept({46, 610}, inactive, active, {restored, doors_off});
    } else {
        b.accept({46, 610}, inactive, active, {doors_off});
    }
    b.accept({47, 610}, inactive, active, {});
}

void recover(bool speeding)
{
    Bench b;
    b.accept({40, 590}, inactive, inactive, {connected});
    const auto alarm = speeding ? active : inactive;
    const Frame current{41, quint16(speeding ? 601 : 600)};
    if (speeding)
        b.accept(current, inactive, alarm, {speed_on});
    else
        b.accept(current, inactive, alarm, {});
    b.ticks(1500ms);
    b.draw();
    b.reject(current, &RejectionCounters::duplicate);
    b.reject({40, 590}, &RejectionCounters::old_or_ambiguous);
    b.accept({42, 600}, inactive, alarm, {restored});
    if (speeding)
        b.accept({43, 590}, inactive, inactive, {speed_off});
    else
        b.accept({43, 590}, inactive, inactive, {});
}

void burst(unsigned count, bool badCrc = false)
{
    Bench b;
    b.accept({41, 420}, inactive, inactive, {connected});
    const auto frame = [count](unsigned i) -> Frame { return {41 + i, 420, 60, i == count}; };
    const auto before = b.window.transfers();
    for (unsigned i = 1; i <= count; ++i)
        b.send(frame(i), Bench::session, badCrc && i == 32);
    QTest::qSleep(250);
    b.now += 250ms;
    for (unsigned start = 1; start <= count; start += 32) {
        const auto last = std::min(count, start + 31);
        for (unsigned i = start; i <= last; ++i) {
            if (badCrc && i == 32)
                ++b.expected.rejected.crc;
            else if (i == count)
                b.plan(frame(i), active, inactive, {doors_on});
            else
                b.plan(frame(i), inactive, inactive, {});
        }
        b.turn(start == 1 ? Trigger::ready : Trigger::continuation, last < count);
    }
    const auto turns = b.turns;
    QCoreApplication::sendPostedEvents(&b.loop, QEvent::MetaCall);
    CHECK(b.turns == turns && b.window.transfers() == before);
    b.draw();
    CHECK(b.model.snapshot().frame_number == 41 + count);
}

void sustainedAlarm()
{
    Bench b;
    b.accept({40, 590}, inactive, inactive, {connected});
    b.accept({41, 601}, inactive, active, {speed_on});
    for (unsigned i = 42; i <= 70; ++i)
        b.accept({i, 601}, inactive, active, {});
    b.ticks(1500ms);
    b.draw();
}

void betweenDraws(bool keep)
{
    Bench b;
    b.accept({40, 590}, inactive, inactive, {connected});
    const auto before = b.window.transfers();
    const Frame a{41, 610, 60, true}, z{42, quint16(keep ? 600 : 590)};
    QTest::qSleep(100);
    b.now += 100ms;
    b.send(a);
    QTest::qSleep(100);
    b.now += 100ms;
    b.send(z);
    QTest::qSleep(50);
    b.now += 50ms;
    b.plan(a, active, active, {doors_on, speed_on});
    if (keep)
        b.plan(z, inactive, active, {doors_off});
    else
        b.plan(z, inactive, inactive, {doors_off, speed_off});
    b.turn(Trigger::ready);
    CHECK(b.window.transfers() == before);
    b.draw();
}

} // namespace

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    app.setQuitOnLastWindowClosed(false);
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    CHECK(encode({42, 0}, 1, false).toHex() == "504701000000002a0000003cffe701e00c1c03520001d022");
    {
        Bench b;
        b.accept({41, 601, 60, true}, active, active, {connected, doors_on, speed_on});
        b.ticks(125ms);
        b.draw();
        b.controls();
        b.accept({42, 600}, inactive, active, {doors_off});
    }
    readings();
    sustainedAlarm();
    order();
    for (const bool variant : {false, true}) {
        alarms(variant);
        recover(variant);
        betweenDraws(variant);
    }
    for (unsigned count : {32u, 33u, 65u})
        burst(count);
    burst(33, true);
}
