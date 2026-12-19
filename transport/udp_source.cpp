#ifdef _WIN32
#include <winsock2.h>
#else
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#endif

#include "udp_source.hpp"
#include "frame.h"

#include <QNetworkProxy>

#include <cstdio>
#include <utility>

namespace peregon {
namespace {

bool verifiedBinding(qintptr descriptor, quint16 port)
{
    int reuse = 0;
#ifdef _WIN32
    const auto fd = static_cast<SOCKET>(descriptor);
    int enabled = 0;
    int length = sizeof(enabled);
    if (getsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                   reinterpret_cast<char *>(&enabled), &length) != 0 || !enabled)
        return false;
    if (getsockopt(fd, SOL_SOCKET, SO_REUSEADDR,
                   reinterpret_cast<char *>(&reuse), &length) != 0 || reuse)
        return false;
#else
    const auto fd = static_cast<int>(descriptor);
    socklen_t length = sizeof(reuse);
#ifdef SO_REUSEPORT
    if (getsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &reuse, &length) != 0 || reuse)
        return false;
#endif
    if (getsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, &length) != 0 || reuse)
        return false;
#endif
    sockaddr_in address{};
    length = sizeof(address);
    return getsockname(fd, reinterpret_cast<sockaddr *>(&address), &length) == 0
        && length == sizeof(address) && address.sin_family == AF_INET
        && ntohl(address.sin_addr.s_addr) == INADDR_LOOPBACK
        && port != 0 && ntohs(address.sin_port) == port;
}

} // namespace

UdpSource::UdpSource(quint16 port, std::function<InputTime()> now)
{
    socket_->setProxy(QNetworkProxy::NoProxy);
    const QHostAddress address(QHostAddress::LocalHost);
    constexpr auto flags = QAbstractSocket::DontShareAddress;
    if (qEnvironmentVariableIsSet("PEREGON_TRACE_BIND")) {
        std::fprintf(stderr, "PG-BIND address=%s port=%u flags=%u\n",
                     address.toString().toLatin1().constData(), unsigned(port), unsigned(flags));
        std::fflush(stderr);
    }
    // The OS can enqueue packets before Qt returns from bind. Use the
    // earliest possible opening time, and retain it only on success.
    const auto opening = now();
    if (!socket_->bind(address, port, flags)) {
        error_ = socket_->errorString();
        socket_.reset();
        return;
    }
    if ((port && socket_->localPort() != port)
        || !verifiedBinding(socket_->socketDescriptor(), socket_->localPort())) {
        error_ = QStringLiteral("Exclusive loopback UDP binding could not be verified");
        socket_.reset();
        return;
    }
    opened_ = opening;
}

bool UdpSource::isOpen() const
{
    return socket_ && socket_->state() == QAbstractSocket::BoundState
        && socket_->socketDescriptor() != -1;
}

void UdpSource::close()
{
    if (socket_)
        socket_->close();
    size_ = -1;
}

void UdpSource::onReady(QObject &context, std::function<void()> notify)
{
    if (isOpen())
        QObject::connect(&*socket_, &QUdpSocket::readyRead, &context, std::move(notify));
}

QueueState UdpSource::poll() const
{
    // hasPendingDatagrams() alone cannot distinguish an empty queue from
    // a socket error. Readiness also covers an actual zero-byte datagram.
    if (!isOpen())
        return QueueState::error;
#ifdef _WIN32
    WSAPOLLFD fd{static_cast<SOCKET>(socket_->socketDescriptor()), POLLRDNORM, 0};
    const int ready = WSAPoll(&fd, 1, 0);
#else
    pollfd fd{static_cast<int>(socket_->socketDescriptor()), POLLIN, 0};
    const int ready = ::poll(&fd, 1, 0);
#endif
    if (ready == 0)
        return QueueState::empty;
    if (ready < 0 || (fd.revents & (POLLERR | POLLHUP | POLLNVAL)))
        return QueueState::error;
    return (fd.revents & fd.events) ? QueueState::available : QueueState::error;
}

ReadStatus UdpSource::take()
{
    static_assert(std::tuple_size_v<decltype(bytes_)> == PG_FRAME_SIZE);
    size_ = isOpen() ? socket_->pendingDatagramSize() : -1;
    if (size_ < 0)
        return ReadStatus::error;

    // Qt discards one complete datagram for maxSize == 0. Never pass a
    // truncated prefix to the decoder, even when its checksum is correct.
    const auto capacity = size_ == PG_FRAME_SIZE ? PG_FRAME_SIZE : 0;
    const auto received = socket_->readDatagram(reinterpret_cast<char *>(bytes_.data()), capacity);
    if (received < 0 || (capacity && received != size_)) {
        size_ = -1;
        return received < 0 ? ReadStatus::error : ReadStatus::error_after_take;
    }
    return ReadStatus::taken;
}

Sample UdpSource::decode() const
{
    if (size_ != PG_FRAME_SIZE)
        return InputFailure::length;

    pg_frame f{};
    switch (pg_decode_frame(bytes_.data(), bytes_.size(), &f)) {
    case PG_DECODE_OK:
        return TelemetryInput{.frame_number = f.frame_number,
                              .session = f.session,
                              .speed_tenths_kmh = f.speed_tenths_kmh,
                              .speed_limit_kmh = f.speed_limit_kmh,
                              .effort_percent = f.effort_percent,
                              .pressure_kpa = f.pressure_kpa,
                              .voltage_v = f.voltage_v,
                              .distance_m = f.distance_m,
                              .doors_open = f.doors_open};
    case PG_DECODE_LENGTH: return InputFailure::length;
    case PG_DECODE_SIGNATURE: return InputFailure::signature;
    case PG_DECODE_VERSION: return InputFailure::version;
    case PG_DECODE_FLAGS: return InputFailure::flags;
    case PG_DECODE_CRC: return InputFailure::crc;
    case PG_DECODE_RANGE: return InputFailure::range;
    }
    return InputFailure::range;
}

} // namespace peregon
