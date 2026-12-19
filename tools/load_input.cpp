#include "load_input.hpp"

#include <QEventLoop>
#include <QHostAddress>
#include <QNetworkProxy>
#include <QTcpSocket>
#include <QTimer>
#include <QUdpSocket>

#include <array>
#include <cstdio>
#include <stdexcept>
#include <thread>

namespace measure {
using namespace std::chrono_literals;
namespace {

std::array<uint8_t, PG_FRAME_SIZE> packet(int position, Mode mode)
{
    std::array<uint8_t, PG_FRAME_SIZE> bytes{'P', 'G', 1};
    const auto put = [&](int offset, uint16_t value) {
        bytes[offset] = static_cast<uint8_t>(value >> 8);
        bytes[offset + 1] = static_cast<uint8_t>(value);
    };
    const bool warm = position < 0;
    const bool reduced = mode == Mode::outage ? position == -99
                                              : mode != Mode::baseline && position >= 200;
    const int step = reduced && mode == Mode::dynamic ? position - 200 : 0;
    bytes[3] = step % 2;
    put(6, position + 101); // The high word of the frame number is always zero.
    put(8, 720 + step % 101);
    put(10, reduced ? 60 - step % 31 : 80);
    put(12, warm ? 0 : position % 201 - 100);
    put(14, warm ? 100 : 200 + position);
    put(16, warm ? 2800 : 3000 + position);
    put(18, warm ? 2300 : 2000 - 2 * position);
    put(20, 1);

    uint16_t crc = 0xffff;
    for (int i = 0; i < PG_FRAME_SIZE - 2; ++i) {
        crc ^= bytes[i] << 8;
        for (int bit = 0; bit < 8; ++bit)
            crc = static_cast<uint16_t>((crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0));
    }
    put(22, crc);
    return bytes;
}

Time tick(Time due, std::chrono::milliseconds period)
{
    if (Clock::now() > due)
        throw std::runtime_error("Previous operation overran the next transmission");
    std::this_thread::sleep_until(due);
    const auto started = Clock::now();
    if (started >= due + period)
        throw std::runtime_error("Missed transmission slot");
    return started;
}

std::vector<Sent> sendSeries(quint16 udpPort, Mode mode, unsigned count, const auto &due)
{
    std::vector<Sent> sent;
    sent.reserve(count);
    QUdpSocket socket;
    socket.setProxy(QNetworkProxy::NoProxy);
    if (!socket.bind(QHostAddress::LocalHost, 0, QUdpSocket::DontShareAddress))
        throw std::runtime_error("Cannot bind UDP sender");
    for (unsigned n = 1; n <= count; ++n) {
        const auto bytes = packet(int(n) - 101, mode);
        pg_frame fields{};
        if (pg_decode_frame(bytes.data(), bytes.size(), &fields) != PG_DECODE_OK)
            throw std::runtime_error("Invalid generated frame");
        const auto started = tick(due(n), 100ms);
        if (socket.writeDatagram(reinterpret_cast<const char *>(bytes.data()), PG_FRAME_SIZE,
                                 QHostAddress::LocalHost, udpPort) != PG_FRAME_SIZE)
            throw std::runtime_error("Failed UDP transmission");
        sent.push_back({started, fields});
    }
    return sent;
}

} // namespace

std::vector<Sent> transmit(quint16 udpPort, Time begin, Mode mode)
{
    return sendSeries(udpPort, mode, 700, [begin](unsigned n) { return begin + (int(n) - 101) * 100ms; });
}

std::vector<Sent> transmitOutage(quint16 udpPort, const std::function<Time(unsigned)> &due)
{
    return sendSeries(udpPort, Mode::outage, outageFrames, due);
}

std::vector<Reply> pollStatus(quint16 httpPort, Time begin, int count)
{
    const QByteArray request = "GET /api/v1/status HTTP/1.1\r\nHost: 127.0.0.1:" +
        QByteArray::number(httpPort) + "\r\nConnection: close\r\n\r\n";
    std::vector<Reply> replies;
    replies.reserve(count);
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    for (int i = 0; i < count; ++i) {
        const auto due = begin + i * 50ms;
        const auto endSlot = due + 50ms;
        qint64 written = 0;
        Time sent{};
        QTcpSocket socket;
        socket.setProxy(QNetworkProxy::NoProxy);
        socket.setReadBufferSize(65536);
        QObject::connect(&socket, &QTcpSocket::errorOccurred, &loop, &QEventLoop::quit);
        QObject::connect(&socket, &QTcpSocket::disconnected, &loop, &QEventLoop::quit);
        // A response may finish after the next slot opens. Check the actual
        // write against that slot, never issue a replacement for a missed one.
        QObject::connect(&socket, &QTcpSocket::bytesWritten, &loop, [&](qint64 size) {
            written += size;
            sent = Clock::now();
        });
        std::this_thread::sleep_until(due);
        const auto started = Clock::now();
        if (started < due || started >= endSlot) {
            std::fprintf(stderr, "Missed HTTP slot %d before connect\n", i);
            throw std::runtime_error("Invalid HTTP schedule");
        }
        timeout.start(2000);
        socket.connectToHost(QHostAddress::LocalHost, httpPort);
        if (socket.write(request) != request.size())
            throw std::runtime_error("Failed HTTP request");
        loop.exec();
        const auto finished = Clock::now();
        if (!timeout.isActive() || socket.error() != QAbstractSocket::RemoteHostClosedError)
            throw std::runtime_error("Status request timed out or failed");
        timeout.stop();
        if (written != request.size() || sent < started || sent >= endSlot) {
            std::fprintf(stderr, "Incomplete or late HTTP write in slot %d\n", i);
            throw std::runtime_error("Invalid HTTP transmission");
        }
        const auto response = socket.readAll();
        const auto end = response.indexOf("\r\n\r\n");
        if (end < 0 || !response.startsWith("HTTP/1.1 200 OK\r\n"))
            throw std::runtime_error("Expected HTTP 200");
        const auto header = response.left(end + 2);
        const auto body = response.mid(end + 4);
        if (!header.contains("\r\nContent-Type: application/json\r\n") ||
            !header.contains("\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n"))
            throw std::runtime_error("Invalid status response headers or body length");
        replies.push_back({started, finished, body, sent - due});
    }
    return replies;
}

} // namespace measure
