#pragma once

#include "trip.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace peregon {

inline constexpr std::size_t history_page_size = 50;

struct HistoryRow {
    std::int64_t id;
    Event event;
};

struct HistoryRequest {
    std::uint64_t generation;
    std::uint64_t number;
    std::optional<std::int64_t> before;

    bool operator==(const HistoryRequest &) const = default;
};

struct HistoryPage {
    HistoryRequest request;
    std::vector<HistoryRow> rows;
    std::string error;
};

// Owned by the main thread for the entire run, including while the journal is hidden.
class HistoryView {
public:
    [[nodiscard]] std::optional<HistoryRequest> open();
    [[nodiscard]] std::optional<HistoryRequest> refresh();
    [[nodiscard]] std::optional<HistoryRequest> next();
    void close();
    [[nodiscard]] bool apply(HistoryPage page);

    [[nodiscard]] bool isOpen() const noexcept { return open_; }
    [[nodiscard]] bool loading() const noexcept { return pending_.has_value(); }
    [[nodiscard]] bool atEnd() const noexcept { return end_; }
    [[nodiscard]] bool canNext() const noexcept;
    [[nodiscard]] std::optional<std::int64_t> boundary() const noexcept;
    [[nodiscard]] const std::vector<HistoryRow> &rows() const noexcept { return rows_; }
    [[nodiscard]] const std::string &error() const noexcept { return error_; }
    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }
    // Request number of the displayed page, zero before the first successful read.
    [[nodiscard]] std::uint64_t pageNumber() const noexcept { return page_number_; }

private:
    bool open_{};
    bool end_{};
    std::uint64_t generation_{};
    std::uint64_t request_number_{};
    std::uint64_t page_number_{};
    std::optional<HistoryRequest> pending_;
    std::vector<HistoryRow> rows_;
    std::string error_;
};

} // namespace peregon
