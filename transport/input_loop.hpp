#pragma once

#include "dispatcher.hpp"

#include <QObject>
#include <QTimer>

namespace peregon {

// Lives on the event thread. The open source and the model outlive this loop.
class InputLoop final : public QObject {
public:
    InputLoop(InputSource &source, TripModel &model,
              std::function<InputTime()> now = std::chrono::steady_clock::now,
              std::function<void()> changed = {});
    void notify();
    void stop();
    [[nodiscard]] const InputStats &stats() const { return dispatcher_.stats(); }

private:
    void schedule(Trigger trigger);

    Dispatcher dispatcher_;
    std::function<void()> changed_;
    QTimer timer_;
    std::optional<Trigger> pending_;
    bool blocked_{};
    bool stopped_{};
};

} // namespace peregon
