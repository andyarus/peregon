#include "input_loop.hpp"

#include <utility>

namespace peregon {

InputLoop::InputLoop(InputSource &source, TripModel &model, std::function<InputTime()> now,
                     std::function<void()> changed)
    : dispatcher_(source, model, std::move(now)), changed_(std::move(changed)), timer_(this)
{
    timer_.setTimerType(Qt::PreciseTimer);
    connect(&timer_, &QTimer::timeout, this, [this] { schedule(Trigger::tick); });
    timer_.start(25);
    notify(); // Include data already waiting when the source was attached.
}

void InputLoop::notify()
{
    schedule(Trigger::ready);
}

void InputLoop::schedule(Trigger trigger)
{
    if (stopped_ || (blocked_ && trigger != Trigger::tick))
        return;
    if (pending_) {
        if (trigger == Trigger::tick)
            pending_ = trigger;
        return;
    }
    pending_ = trigger;
    QMetaObject::invokeMethod(this, [this] {
        if (stopped_)
            return;
        const auto request = *pending_;
        pending_.reset();
        const auto next = dispatcher_.service(request);
        if (changed_)
            changed_();
        blocked_ = next == Next::retry;
        if (next == Next::more)
            schedule(Trigger::continuation);
    }, Qt::QueuedConnection);
}

void InputLoop::stop()
{
    stopped_ = true;
    dispatcher_.stop();
    timer_.stop();
}

} // namespace peregon
