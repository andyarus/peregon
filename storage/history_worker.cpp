#include "history_worker.hpp"

#include <utility>

namespace peregon {

HistoryWorker::HistoryWorker(QString file, HistoryCallbacks callbacks, WriteObserver observe)
    : file_(std::move(file)), callbacks_(std::move(callbacks)), observe_(std::move(observe))
{
}

HistoryWorker::~HistoryWorker()
{
    finishWrites();
    wait();
}

bool HistoryWorker::enqueue(const Event &event)
{
    bool accepted;
    std::size_t depth;
    {
        std::lock_guard lock(mutex_);
        accepted = available_ && !closing_ && writes_.size() < capacity;
        if (accepted) {
            writes_.push_back(event);
            ready_.notify_one();
        }
        depth = writes_.size();
    }
    if (queue_.attempted)
        queue_.attempted(event, depth, accepted);
    return accepted;
}

void HistoryWorker::request(std::optional<HistoryRequest> request)
{
    std::lock_guard lock(mutex_);
    if (available_ && !closing_) {
        read_ = request;
        ready_.notify_one();
    }
}

void HistoryWorker::finishWrites()
{
    std::lock_guard lock(mutex_);
    closing_ = true;
    read_.reset();
    ready_.notify_one();
}

void HistoryWorker::run()
{
    HistoryStore store;
    const auto error = store.open(file_);
    {
        std::lock_guard lock(mutex_);
        available_ = error.isEmpty();
    }
    QMetaObject::invokeMethod(this, [this, error] {
        if (callbacks_.opened)
            callbacks_.opened(error);
    }, Qt::QueuedConnection);
    if (!error.isEmpty())
        return;

    bool preferRead = false;
    for (;;) {
        std::optional<Event> event;
        std::size_t depth{};
        std::optional<HistoryRequest> request;
        {
            std::unique_lock lock(mutex_);
            ready_.wait(lock, [this] { return closing_ || read_ || !writes_.empty(); });
            if (closing_ && writes_.empty())
                return;
            if (read_ && (preferRead || writes_.empty())) {
                request = std::exchange(read_, std::nullopt);
                preferRead = false;
            } else {
                event = writes_.front();
                writes_.pop_front();
                depth = writes_.size();
                preferRead = true;
            }
        }

        if (event) {
            if (queue_.taken)
                queue_.taken(*event, depth);
            auto result = store.append(*event, observe_);
            QMetaObject::invokeMethod(this, [this, saved = *event, result] {
                if (callbacks_.written)
                    callbacks_.written(saved, result);
            }, Qt::QueuedConnection);
            if (queue_.replyPosted)
                queue_.replyPosted(*event);
        } else {
            auto page = store.read(*request);
            QMetaObject::invokeMethod(this, [this, page = std::move(page)]() mutable {
                if (callbacks_.page)
                    callbacks_.page(std::move(page));
            }, Qt::QueuedConnection);
        }
    }
}

} // namespace peregon
