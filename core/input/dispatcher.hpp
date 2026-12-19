#pragma once

#include "trip.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <variant>

namespace peregon {

using Sample = std::variant<TelemetryInput, InputFailure>;
enum class QueueState { available, empty, error };
enum class ReadStatus { taken, error, error_after_take };

// One consumer. Only take() removes a unit. The dispatcher timestamps it
// before deciding whether to call decode() or discard it without inspection.
class InputSource {
public:
    virtual ~InputSource() = default;
    [[nodiscard]] virtual InputTime openedAt() const = 0;
    [[nodiscard]] virtual QueueState poll() const = 0;
    [[nodiscard]] virtual ReadStatus take() = 0;
    [[nodiscard]] virtual Sample decode() const = 0;
};

struct InputStats {
    std::optional<InputTime> last_accepted;
    std::uint64_t discarded_pause{};
    std::uint64_t discarded_error{};
    std::uint64_t failures{};
    bool fault{};

    bool operator==(const InputStats &) const = default;
};

enum class Trigger { ready, tick, continuation };
enum class Next { idle, more, retry };

class Dispatcher {
public:
    // Construct after opening the source. All calls run on its owning thread.
    Dispatcher(InputSource &source, TripModel &model,
               std::function<InputTime()> now = std::chrono::steady_clock::now);
    Dispatcher(const Dispatcher &) = delete;
    Dispatcher &operator=(const Dispatcher &) = delete;

    [[nodiscard]] Next service(Trigger trigger);
    [[nodiscard]] const InputStats &stats() const noexcept { return stats_; }
    void stop() noexcept { stopped_ = true; }

private:
    enum class Drain { none, pause, error };
    Next processBatch();
    void observe(InputTime time);
    void discard();
    Next fail(bool removed);

    InputSource &source_;
    TripModel &model_;
    std::function<InputTime()> now_;
    InputTime last_service_;
    InputStats stats_;
    Drain drain_{Drain::none};
    bool wait_for_tick_{};
    bool stopped_{};
};

} // namespace peregon
