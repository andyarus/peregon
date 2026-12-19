#include "udp_source.hpp"

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QThread>
#include <QUdpSocket>
#include <QtEndian>

#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <variant>

namespace {

using namespace peregon;
using enum IngestResult;

#define CHECK(condition) do { if (!(condition)) throw std::runtime_error( \
    "line " + std::to_string(__LINE__) + ": " #condition); } while (false)

const auto initial = QByteArray::fromHex("504701000000002901a4003c000f01620c1d03db000112ef");
const auto stopped = QByteArray::fromHex("504701000000002a0000003cffe701e00c1c03520001d022");
const auto moving = QByteArray::fromHex("504701000000002a01d3003cffe701e00c1c035200019d22");

void updateCrc(QByteArray &packet)
{
    quint16 sum = 0xffff;
    for (int i = 0; i < 22; ++i) {
        sum ^= static_cast<quint8>(packet[i]) << 8;
        for (int bit = 0; bit < 8; ++bit)
            sum = static_cast<quint16>((sum << 1) ^ ((sum & 0x8000) ? 0x1021 : 0));
    }
    qToBigEndian(sum, packet.data() + 22);
}

void checkSnapshot(const TripSnapshot &s, const QByteArray &reference, quint64 count,
                   IngestResult rejection = accepted, bool repeated = false)
{
    const auto *p = reference.constData();
    CHECK(s.accepted_frames == count);
    CHECK(s.frame_number == qFromBigEndian<quint32>(p + 4));
    CHECK(s.session == qFromBigEndian<quint16>(p + 20));
    CHECK(s.speed_tenths_kmh == qFromBigEndian<quint16>(p + 8));
    CHECK(s.speed_limit_kmh == qFromBigEndian<quint16>(p + 10));
    CHECK(s.effort_percent == qFromBigEndian<qint16>(p + 12));
    CHECK(s.pressure_kpa == qFromBigEndian<quint16>(p + 14));
    CHECK(s.voltage_v == qFromBigEndian<quint16>(p + 16));
    CHECK(s.distance_m == qFromBigEndian<quint16>(p + 18));
    CHECK(s.doors_open == bool(p[3] & 1));
    const auto &c = s.rejected;
    CHECK(c.length == (rejection == length));
    CHECK(c.signature == (rejection == signature));
    CHECK(c.version == (rejection == version));
    CHECK(c.flags == (rejection == flags));
    CHECK(c.crc == (rejection == crc));
    CHECK(c.range == (rejection == range));
    CHECK(c.session == (rejection == session));
    CHECK(c.duplicate == quint64(rejection == duplicate) + repeated);
    CHECK(c.old_or_ambiguous == (rejection == old_or_ambiguous));
}

struct Loopback {
    explicit Loopback(quint16 port) : source(port)
    {
        CHECK(sender.bind(QHostAddress::LocalHost, 0, QUdpSocket::DontShareAddress));
    }

    UdpSource source;
    QUdpSocket sender;

    void deliver(TripModel &model, const QByteArray &wire, IngestResult expected)
    {
        CHECK(source.poll() == QueueState::empty);
        CHECK(sender.writeDatagram(wire, QHostAddress::LocalHost, source.port()) == wire.size());
        QDeadlineTimer deadline(2000);
        while (source.poll() == QueueState::empty) {
            CHECK(!deadline.hasExpired());
            QThread::yieldCurrentThread();
        }
        CHECK(source.poll() == QueueState::available);
        CHECK(source.take() == ReadStatus::taken);
        CHECK(source.lastSize() == wire.size());
        const auto sample = source.decode();
        CHECK(source.poll() == QueueState::empty);
        if (auto failure = std::get_if<InputFailure>(&sample)) {
            CHECK(model.reject(*failure) == expected);
        } else {
            CHECK(expected == accepted || expected == session || expected == duplicate
                  || expected == old_or_ambiguous);
            CHECK(model.ingest(std::get<TelemetryInput>(sample)) == expected);
        }
    }

    void reject(const QByteArray &wire, IngestResult reason, const QByteArray &fixed = stopped)
    {
        TripModel model(1);
        deliver(model, initial, accepted);
        checkSnapshot(model.snapshot(), initial, 1);
        deliver(model, wire, reason);
        checkSnapshot(model.snapshot(), initial, 1, reason);
        deliver(model, fixed, accepted);
        checkSnapshot(model.snapshot(), fixed, 2, reason);
        deliver(model, fixed, duplicate);
        checkSnapshot(model.snapshot(), fixed, 2, reason, true);
    }
};

void checkProtocol(Loopback &udp)
{
    for (int size = 0; size < 24; ++size)
        udp.reject(stopped.left(size), length);
    for (int size : {25, 255, 256, 257, 279, 280, 281, 536, 1024})
        udp.reject(stopped.leftJustified(size, 'x'), length);

    for (int bit = 0; bit < 192; ++bit) {
        auto packet = stopped;
        packet[bit / 8] ^= char(1u << (bit % 8));
        const auto reason = bit < 16 ? signature : bit < 24 ? version
            : bit > 24 && bit < 32 ? flags : crc;
        udp.reject(packet, reason);
        if (bit < 32 && bit != 24) {
            updateCrc(packet);
            udp.reject(packet, reason);
        }
    }
    udp.reject(stopped.left(22) + moving.right(2), crc);
    udp.reject(moving.left(22) + stopped.right(2), crc, moving);

    // Apply both defects before computing (and optionally corrupting) the CRC.
    const auto reasons = {length, signature, version, flags, crc, range, session,
                          duplicate, old_or_ambiguous};
    for (auto first : reasons) {
        for (auto second : reasons) {
            if (first > second || (first == duplicate && second == old_or_ambiguous)) continue;
            auto has = [=](IngestResult reason) { return first == reason || second == reason; };
            auto packet = stopped;
            if (has(signature)) packet[0] = 'X';
            if (has(version)) packet[2] = 2;
            if (has(flags)) packet[3] = 2;
            if (has(range)) qToBigEndian<quint16>(1001, packet.data() + 14);
            if (has(session)) packet[21] = 2;
            if (has(duplicate)) packet[7] = 41;
            if (has(old_or_ambiguous)) packet[7] = 40;
            updateCrc(packet);
            if (has(crc)) packet[22] ^= 1;
            if (has(length)) packet.append('x');
            udp.reject(packet, first);
        }
    }
    for (int offset : {8, 10, 12, 14, 16, 20}) {
        auto packet = stopped;
        qToBigEndian<quint16>(offset == 20 ? 0 : 6000, packet.data() + offset);
        updateCrc(packet);
        udp.reject(packet, range);
    }
    auto open = stopped;
    open[3] = 1;
    updateCrc(open);
    for (const auto &packet : {stopped, moving, open}) {
        TripModel model(1);
        udp.deliver(model, initial, accepted);
        udp.deliver(model, packet, accepted);
        checkSnapshot(model.snapshot(), packet, 2);
    }
    for (quint32 start : {41u, 0xffffffffu}) {
        auto first = initial;
        qToBigEndian(start, first.data() + 4);
        qToBigEndian<quint16>(0x0102, first.data() + 20);
        updateCrc(first);
        for (quint32 delta : {0u, 1u, 0x7fffffffu, 0x80000000u, 0x80000001u}) {
            auto next = first;
            qToBigEndian<quint32>(start + delta, next.data() + 4);
            updateCrc(next);
            TripModel model(0x0102);
            udp.deliver(model, first, accepted);
            const auto result = delta == 0 ? duplicate : delta < 0x80000000u ? accepted : old_or_ambiguous;
            udp.deliver(model, next, result);
            if (result == accepted) checkSnapshot(model.snapshot(), next, 2);
            else checkSnapshot(model.snapshot(), first, 1, result);
        }
    }
}

void checkOpeningTime()
{
    using namespace std::chrono_literals;
    for (auto gap : {1499ms, 1500ms, 2100ms}) {
        QUdpSocket reservation;
        CHECK(reservation.bind(QHostAddress::LocalHost, 0, QUdpSocket::DontShareAddress));
        const auto port = reservation.localPort();
        const InputTime start{5s};
        // The port cannot be acquired if the opening clock is sampled late.
        UdpSource source(port, [&] {
            reservation.close();
            return start;
        });
        CHECK(source.isOpen() && source.port() == port && source.openedAt() == start);
        QUdpSocket sender;
        CHECK(sender.bind(QHostAddress::LocalHost, 0, QUdpSocket::DontShareAddress));
        auto send = [&] {
            CHECK(sender.writeDatagram(stopped, QHostAddress::LocalHost, port) == stopped.size());
            QDeadlineTimer deadline(2000);
            while (source.poll() == QueueState::empty) {
                CHECK(!deadline.hasExpired());
                QThread::yieldCurrentThread();
            }
            CHECK(source.poll() == QueueState::available);
        };
        send();
        auto now = start + gap;
        TripModel model(1);
        Dispatcher dispatcher(source, model, [&] { return now; });
        CHECK(dispatcher.service(Trigger::ready) == Next::idle);
        CHECK(source.poll() == QueueState::empty);
        CHECK(dispatcher.stats().discarded_pause == (gap >= 1500ms));
        if (gap >= 1500ms) {
            CHECK(!model.snapshot().frame_number && !dispatcher.stats().last_accepted);
            now += 1ms;
            send();
            CHECK(dispatcher.service(Trigger::tick) == Next::idle);
        }
        CHECK(dispatcher.stats().last_accepted == now && !dispatcher.stats().fault);
        checkSnapshot(model.snapshot(), stopped, 1);
    }
}

void checkBinding()
{
    Loopback udp(0);
    const auto port = udp.source.port();
    CHECK(udp.source.isOpen() && port != 0);
    TripModel model(1);
    udp.deliver(model, initial, accepted);
    UdpSource competitor(port);
    CHECK(!competitor.isOpen() && !competitor.errorString().isEmpty());
    CHECK(competitor.port() == 0 && competitor.take() == ReadStatus::error);
    competitor.onReady(udp.sender, [] { std::abort(); });
    competitor.close();
    CHECK(competitor.poll() == QueueState::error);
    udp.deliver(model, stopped, accepted);

    const auto share = QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint;
    QUdpSocket probe;
    CHECK(!probe.bind(QHostAddress::LocalHost, port, share));
    CHECK(probe.error() == QUdpSocket::AddressInUseError
          || probe.error() == QUdpSocket::SocketAccessError);
    checkProtocol(udp);
    udp.source.close();
    CHECK(!udp.source.isOpen());
    CHECK(udp.source.poll() == QueueState::error);
    CHECK(udp.source.take() == ReadStatus::error);

    probe.close();
    CHECK(probe.bind(QHostAddress::LocalHost, port, share));
    UdpSource blocked(port);
    CHECK(!blocked.isOpen() && !blocked.errorString().isEmpty());
    probe.close();
    Loopback reopened(port);
    CHECK(reopened.source.isOpen() && reopened.source.port() == port);
    TripModel fresh(1);
    reopened.deliver(fresh, moving, accepted);
    checkSnapshot(fresh.snapshot(), moving, 1);
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    try {
        checkOpeningTime();
        checkBinding();
    } catch (const std::exception &error) {
        std::fprintf(stderr, "UDP loopback: %s\n", error.what());
        return 1;
    }
}
