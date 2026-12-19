#pragma once

#include "history_worker.hpp"
#include "storage_status.hpp"

#include <QObject>
#include <QVariantMap>

#include <functional>

// Owns the history view and accounting on the main thread. All SQL stays on the worker.
class HistorySession final : public QObject {
    Q_OBJECT
public:
    explicit HistorySession(QString file, peregon::WriteObserver observe = {});
    void start();
    void record(const peregon::Event &);
    void shutdown();
    const StorageStatus &status() const { return status_; }
    // Main-thread observation after a successful enqueue (false) or write reply (true).
    std::function<void(const peregon::Event &, bool)> observedWrite;

public slots:
    void historyAction(const QString &action);

signals:
    void initialized();
    void handlingReply();
    void serviceReply();
    void viewChanged();
    void drained();

private:
    void updateView();
    void lost();
    void complete();

    StorageStatus status_;
    peregon::HistoryView view_;
    QVariantList cards_;
    std::uint64_t page_{};
    std::uint64_t pending_{};
    bool overflow_{};
    QString writeError_;
    bool available_{};
    bool stopped_{};
    peregon::HistoryWorker worker_;
};
