#pragma once

#include <QByteArray>
#include <QString>
#include <QThread>

#include <atomic>
#include <functional>
#include <mutex>
#include <utility>

class QTcpSocket;

namespace peregon {

class StatusServer final : public QThread {
    Q_OBJECT
public:
    explicit StatusServer(quint16 port);
    ~StatusServer() override;

    void publish(QByteArray compactJson, QByteArray qualityJson = {});
    void stop();
    // Install before start. Called under the snapshot lock, only to append a timestamp.
    void observeAccess(std::function<void(bool)> trace) { trace_ = std::move(trace); }

signals:
    void listening(quint16 port, QString error);
    void clientsChanged(int count);
    void snapshotAcquired();
    void partialRequest();

private:
    void run() override;
    void readRequest(QTcpSocket *client);

    const quint16 port_;
    std::atomic_bool stopping_{};
    std::mutex mutex_;
    QByteArray latest_;
    QByteArray quality_;
    std::function<void(bool)> trace_;
};

} // namespace peregon
