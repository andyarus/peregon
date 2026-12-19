#pragma once

#include "history_store.hpp"

#include <QThread>

#include <condition_variable>
#include <deque>
#include <mutex>

namespace peregon {

struct HistoryCallbacks {
    // Delivered on the owner's event loop in worker order, after releasing the queue lock.
    std::function<void(QString)> opened;
    std::function<void(Event, QString)> written;
    std::function<void(HistoryPage)> page;
};

class HistoryWorker final : public QThread {
public:
    static constexpr std::size_t capacity = 256;
    HistoryWorker(QString file, HistoryCallbacks callbacks, WriteObserver observe = {});
    ~HistoryWorker() override;

    [[nodiscard]] bool enqueue(const Event &);
    // A null request cancels any read that has not yet started.
    void request(std::optional<HistoryRequest>);
    void finishWrites();

private:
    void run() override;
    QString file_;
    HistoryCallbacks callbacks_;
    WriteObserver observe_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<Event> writes_;
    std::optional<HistoryRequest> read_;
    bool available_{};
    bool closing_{};
};

} // namespace peregon
