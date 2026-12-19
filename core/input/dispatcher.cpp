#include "dispatcher.hpp"

#include <utility>

namespace peregon {
namespace {
constexpr auto pause_limit = std::chrono::milliseconds{1500};
}

Dispatcher::Dispatcher(InputSource &source, TripModel &model, std::function<InputTime()> now)
    : source_(source), model_(model), now_(std::move(now)), last_service_(source.openedAt())
{
}

void Dispatcher::observe(InputTime time)
{
    if (drain_ == Drain::none && time - last_service_ >= pause_limit)
        drain_ = Drain::pause;
    last_service_ = time;
}

void Dispatcher::discard()
{
    if (drain_ == Drain::pause)
        ++stats_.discarded_pause;
    else
        ++stats_.discarded_error;
}

Next Dispatcher::fail(bool removed)
{
    ++stats_.failures;
    stats_.fault = true;
    wait_for_tick_ = true;
    if (drain_ == Drain::none)
        drain_ = Drain::error;
    if (removed)
        discard();
    return Next::retry;
}

Next Dispatcher::service(Trigger trigger)
{
    if (stopped_)
        return Next::idle;
    if (wait_for_tick_ && trigger != Trigger::tick)
        return Next::retry;
    wait_for_tick_ = false;

    // Probe again after the 32nd unit. Only confirmed emptiness ends a drain.
    bool rechecked = false;
    unsigned count = 0;
    for (;;) {
        // Decoding the previous unit may itself have spanned a pause.
        observe(now_());
        const auto pending = source_.poll();
        if (pending == QueueState::error) {
            observe(now_());
            return fail(false);
        }
        if (pending == QueueState::empty) {
            // The thread may have stalled on either side of the OS probe.
            // Confirm an old empty result again before admitting new input.
            const auto finished = now_();
            const bool stalled = finished - last_service_ >= pause_limit;
            observe(finished);
            if (stalled) {
                if (rechecked)
                    return Next::more;
                rechecked = true;
                continue;
            }
            drain_ = Drain::none;
            stats_.fault = false;
            return Next::idle;
        }
        if (count == 32)
            return Next::more;

        const auto result = source_.take();
        ++count;
        const auto read_at = now_();
        observe(read_at);
        if (result != ReadStatus::taken)
            return fail(result == ReadStatus::error_after_take);
        if (drain_ != Drain::none) {
            discard();
            continue;
        }

        const auto sample = source_.decode();
        if (const auto *failure = std::get_if<InputFailure>(&sample))
            (void)model_.reject(*failure);
        else if (model_.ingest(std::get<TelemetryInput>(sample)) == IngestResult::accepted)
            stats_.last_accepted = read_at;
    }
}

} // namespace peregon
