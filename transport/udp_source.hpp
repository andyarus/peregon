#pragma once

#include "dispatcher.hpp"

#include <QUdpSocket>

#include <array>
#include <optional>

namespace peregon {

class UdpSource final : public InputSource {
public:
    // Port zero is reserved for loopback tests with an OS-assigned port.
    explicit UdpSource(quint16 port = 45454,
                       std::function<InputTime()> now = std::chrono::steady_clock::now);
    [[nodiscard]] InputTime openedAt() const override { return opened_; }
    [[nodiscard]] bool isOpen() const;
    [[nodiscard]] quint16 port() const { return isOpen() ? socket_->localPort() : 0; }
    [[nodiscard]] QString errorString() const { return error_; }
    void close();
    void onReady(QObject &context, std::function<void()> notify);

    [[nodiscard]] QueueState poll() const override;
    [[nodiscard]] ReadStatus take() override;
    [[nodiscard]] Sample decode() const override;
    [[nodiscard]] qint64 lastSize() const { return size_; }

private:
    std::optional<QUdpSocket> socket_{std::in_place};
    InputTime opened_{};
    QString error_;
    std::array<std::uint8_t, 24> bytes_{};
    qint64 size_{-1};
};

} // namespace peregon
