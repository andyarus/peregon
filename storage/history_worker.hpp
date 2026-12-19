#pragma once

#include "history_store.hpp"

#include <QThread>

#include <condition_variable>
#include <deque>
#include <mutex>
#include <utility>

namespace peregon {

struct HistoryCallbacks {
    // Delivered on the owner's event loop in worker order, after releasing the queue lock.
    std::function<void(QString)> opened;
    std::function<void(Event, QString)> written;
    std::function<void(HistoryPage)> page;
};

// Optional bench callbacks run outside the queue lock. Depth is sampled
// inside the lock immediately after the operation, excluding the active write.
struct QueueObserver {
    std::function<void(const Event &, std::size_t, bool)> attempted; // owner thread
    std::function<void(const Event &, std::size_t)> taken;          // worker thread
    std::function<void(const Event &)> replyPosted;                // before next dequeue
};

class HistoryWorker final : public QThread {
public:
    static constexpr std::size_t capacity = 256;
    HistoryWorker(QString file, HistoryCallbacks callbacks, WriteObserver observe = {});
    ~HistoryWorker() override;

    // Install on the owner thread before start().
    void observeQueue(QueueObserver observer)
    {
        if (!isRunning())
            queue_ = std::move(observer);
    }
    [[nodiscard]] bool enqueue(const Event &);
    // A null request cancels any read that has not yet started.
    void request(std::optional<HistoryRequest>);
    void finishWrites();

private:
    void run() override;
    QString file_;
    HistoryCallbacks callbacks_;
    WriteObserver observe_;
    QueueObserver queue_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<Event> writes_;
    std::optional<HistoryRequest> read_;
    bool available_{};
    bool closing_{};
};

} // namespace peregon
