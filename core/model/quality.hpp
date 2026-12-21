#pragma once
#include <algorithm>
#include <cstdint>
#include <optional>
#include <vector>

namespace peregon {

struct LinkQuality {
    std::int64_t gaps{};
    bool gaps_saturated{};
    std::uint64_t intervals{}, outages{}, recoveries{};
    std::optional<std::int64_t> min_ms, max_ms, last_ms, last_outage_ms;
    std::optional<std::uint32_t> last_lost_frame, last_restored_frame;
    std::vector<std::int64_t> recent_ms;
    bool operator==(const LinkQuality &) const = default;
    void addInterval(std::int64_t ms) {
        constexpr std::size_t window = 32;
        ++intervals;
        min_ms = (std::min)(ms, min_ms.value_or(ms));
        max_ms = (std::max)(ms, max_ms.value_or(ms));
        last_ms = ms;
        if (recent_ms.size() == window)
            recent_ms.erase(recent_ms.begin());
        recent_ms.push_back(ms);
    }

    void addGaps(std::uint32_t count) {
        if (gaps > INT64_MAX - count) {
            gaps_saturated = true;
            gaps = INT64_MAX;
        } else {
            gaps += count;
        }
    }
};
} // namespace peregon
