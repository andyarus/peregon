#include "input_loop.hpp"
#include "udp_source.hpp"

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QEvent>
#include <QEventLoop>
#include <QThread>
#include <QTimer>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <optional>

namespace {
using namespace peregon;
using namespace std::chrono_literals;

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "input_loop_test.cpp:%d: %s\n", __LINE__, #condition); \
    std::exit(EXIT_FAILURE); \
} } while (false)

const auto stopped = QByteArray::fromHex("504701000000002a0000003cffe701e00c1c03520001d022");

TelemetryInput stoppedSample()
{
    return {42, 1, 0, 60, -25, 480, 3100, 850, false};
}

struct QueueSource final : InputSource {
    std::deque<Sample> queue;
    mutable std::optional<Sample> current;
    int taken{};
    int attempts{};
    int faults{};
    mutable int decodes{};

    InputTime openedAt() const override { return InputTime{}; }
    QueueState poll() const override
    {
        return queue.empty() ? QueueState::empty : QueueState::available;
    }
    ReadStatus take() override
    {
        ++attempts;
        if (taken == 32 && faults > 0) {
            --faults;
            return ReadStatus::error;
        }
        CHECK(!queue.empty());
        current = queue.front();
        queue.pop_front();
        ++taken;
        return ReadStatus::taken;
    }
    Sample decode() const override
    {
        CHECK(current);
        ++decodes;
        const auto sample = *current;
        current.reset();
        return sample;
    }
};

void turn(InputLoop &loop)
{
    QCoreApplication::sendPostedEvents(&loop, QEvent::MetaCall);
}

void sendSingle(QUdpSocket &sender, const UdpSource &source)
{
    CHECK(sender.writeDatagram(stopped, QHostAddress::LocalHost, source.port()) == 24);
    // Wait for UDP delivery without running the timer or posted callbacks.
    QDeadlineTimer deadline(2000);
    while (source.poll() == QueueState::empty) {
        CHECK(!deadline.hasExpired());
        QThread::yieldCurrentThread();
    }
    CHECK(source.poll() == QueueState::available);
}

void bursts()
{
    QueueSource source;
    TripModel model(1, RunId{1});
    auto now = source.openedAt();
    InputLoop loop(source, model, [&] { return now; });
    for (int i = 0; i < 65; ++i) {
        source.queue.push_back(stoppedSample());
        loop.notify();
    }
    // No new notifications, no timer delivery. Each posted call has one budget.
    for (const int total : {32, 64, 65}) {
        turn(loop);
        CHECK(model.snapshot().accepted_frames == 1);
        CHECK(model.snapshot().rejected.duplicate == static_cast<unsigned>(total - 1));
    }
    CHECK(source.poll() == QueueState::empty);
    CHECK(model.journal().size() == 1 && model.journal().front().type == EventType::connected);
    source.queue.push_back(stoppedSample());
    loop.notify();
    loop.stop();
    turn(loop);
    loop.notify();
    turn(loop);
    CHECK(source.poll() == QueueState::available);
    CHECK(model.snapshot().rejected.duplicate == 64);
}

void udpBurst()
{
    UdpSource source(0);
    CHECK(source.isOpen());
    TripModel model(1, RunId{1});
    InputLoop loop(source, model);
    turn(loop);
    CHECK(!model.snapshot().accepted_frames && source.poll() == QueueState::empty);
    auto *timer = loop.findChild<QTimer *>();
    CHECK(timer && timer->isActive());
    timer->stop();
    int notifications = 0;
    source.onReady(loop, [&] {
        ++notifications;
        loop.notify();
    });

    QUdpSocket sender;
    CHECK(sender.bind(QHostAddress::LocalHost, 0, QUdpSocket::DontShareAddress));
    for (int i = 0; i < 65; ++i)
        CHECK(sender.writeDatagram(stopped, QHostAddress::LocalHost, source.port()) == 24);

    QEventLoop wait;
    QTimer observer;
    QObject::connect(&observer, &QTimer::timeout, &wait, [&] {
        if (model.snapshot().accepted_frames + model.snapshot().rejected.duplicate == 65)
            wait.quit();
    });
    observer.start(1);
    QTimer::singleShot(2000, &wait, &QEventLoop::quit);
    wait.exec();
    CHECK(model.snapshot().accepted_frames == 1);
    CHECK(model.snapshot().rejected.duplicate == 64);
    CHECK(notifications >= 1 && source.poll() == QueueState::empty);
    loop.stop();
}

struct TestSource final : InputSource {
    UdpSource udp{0};
    mutable int polls{};
    int attempts{};
    mutable int decodes{};
    InputTime openedAt() const override { return udp.openedAt(); }
    QueueState poll() const override
    {
        ++polls;
        return udp.poll();
    }
    ReadStatus take() override
    {
        ++attempts;
        return udp.take();
    }
    Sample decode() const override
    {
        ++decodes;
        return udp.decode();
    }
};

template<class Predicate>
void await_timer(Predicate done)
{
    QEventLoop wait;
    QTimer observer;
    QObject::connect(&observer, &QTimer::timeout, &wait, [&] {
        if (done()) wait.quit();
    });
    observer.start(5);
    QTimer::singleShot(2000, &wait, &QEventLoop::quit);
    wait.exec();
    CHECK(done());
}

void quiet_source()
{
    TestSource source;
    CHECK(source.udp.isOpen());
    TripModel model(1, RunId{1});
    const auto start = source.openedAt();
    auto now = start;
    InputLoop loop(source, model, [&] { return now; });
    const auto *timer = loop.findChild<QTimer *>();
    CHECK(timer && timer->isActive() && timer->interval() == 25);
    CHECK(!timer->isSingleShot() && timer->timerType() == Qt::PreciseTimer);
    turn(loop);
    CHECK(source.polls == 1);
    now = start + 1100ms;
    await_timer([&] { return source.polls >= 4; });
    CHECK(source.attempts == 0 && !loop.stats().last_accepted);
    now = start + 2100ms;
    QUdpSocket sender;
    CHECK(sender.bind(QHostAddress::LocalHost, 0, QUdpSocket::DontShareAddress));
    CHECK(model.snapshot().connection == Connection::waiting && model.journal().empty());
    sendSingle(sender, source.udp);
    loop.notify();
    turn(loop);
    CHECK(model.snapshot().frame_number == 42 && loop.stats().last_accepted == now);
    CHECK(loop.stats().discarded_pause == 0 && source.decodes == 1);
    loop.stop();
    CHECK(!timer->isActive());
}

void recovery(int faults, bool controlled = false)
{
    QueueSource source;
    source.faults = faults;
    TripModel model(1, RunId{1});
    auto now = source.openedAt() + 1500ms;
    InputLoop loop(source, model, [&] { return now; });
    auto *timer = loop.findChild<QTimer *>();
    CHECK(timer);
    int ticks = 0;
    QObject::connect(timer, &QTimer::timeout, &loop, [&] {
        ++ticks;
        now += 25ms;
        CHECK(source.attempts <= 32 + ticks);
        if (faults > 1)
            loop.notify();
    });
    for (int i = 0; i < 33; ++i)
        source.queue.push_back(stoppedSample());
    turn(loop);
    CHECK(source.taken == 32 && source.attempts == 32 && loop.stats().discarded_pause == 32);
    turn(loop);
    CHECK(source.taken == 32 && source.attempts == 33 && loop.stats().fault);
    CHECK(source.poll() == QueueState::available);
    loop.notify();
    turn(loop);
    CHECK(source.attempts == 33);

    if (controlled) {
        // Deliver exactly one timeout, with no other event-loop traffic.
        for (int tick = 1; tick <= faults; ++tick) {
            CHECK(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection));
            turn(loop);
            CHECK(ticks == tick && source.attempts == 33 + tick);
            CHECK(loop.stats().fault == (tick < faults));
            if (tick < faults) {
                CHECK(source.poll() == QueueState::available);
                CHECK(source.taken == 32 && loop.stats().discarded_pause == 32);
                loop.notify();
                turn(loop);
                CHECK(source.attempts == 33 + tick);
            }
        }
    } else {
        // Only the real timer can restart the drain. No readyRead connection yet.
        await_timer([&] { return !loop.stats().fault; });
    }
    CHECK(!loop.stats().fault && loop.stats().failures == static_cast<unsigned>(faults));
    CHECK(loop.stats().discarded_pause == 33 && loop.stats().discarded_error == 0);
    CHECK(source.taken == 33 && source.attempts == 33 + faults && source.decodes == 0);
    CHECK(ticks >= faults && !model.snapshot().rejected.length);
    CHECK(!model.snapshot().frame_number && source.poll() == QueueState::empty);
    CHECK(model.snapshot().connection == Connection::waiting && model.journal().empty());
    source.queue.push_back(stoppedSample());
    loop.notify();
    turn(loop);
    CHECK(model.snapshot().frame_number == 42 && model.snapshot().accepted_frames == 1);
    CHECK(source.decodes == 1 && loop.stats().last_accepted == now);
    CHECK(model.snapshot().connection == Connection::live && model.snapshot().age == 0ms);
    CHECK(model.journal().size() == 1 && model.journal().front().type == EventType::connected);
}

void readiness()
{
    // Exercise readyRead separately so a concurrent timer cannot consume
    // the datagram before the platform delivers the socket notification.
    UdpSource source(0);
    CHECK(source.isOpen());
    QUdpSocket sender;
    CHECK(sender.bind(QHostAddress::LocalHost, 0, QUdpSocket::DontShareAddress));
    QEventLoop wait;
    bool notified = false;
    source.onReady(wait, [&] {
        notified = true;
        wait.quit();
    });
    QTimer::singleShot(2000, &wait, &QEventLoop::quit);
    CHECK(sender.writeDatagram(stopped, QHostAddress::LocalHost, source.port()) == 24);
    wait.exec();
    CHECK(notified && source.poll() == QueueState::available);
    CHECK(source.take() == ReadStatus::taken);
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    bursts();
    udpBurst();
    quiet_source();
    recovery(1);
    recovery(3);
    recovery(3, true);
    readiness();
}
