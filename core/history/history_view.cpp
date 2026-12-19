#include "history_view.hpp"

#include <utility>

namespace peregon {

std::optional<HistoryRequest> HistoryView::open()
{
    if (open_)
        return std::nullopt;
    open_ = true;
    return refresh();
}

std::optional<HistoryRequest> HistoryView::refresh()
{
    if (!open_)
        return std::nullopt;
    pending_ = HistoryRequest{++generation_, ++request_number_, std::nullopt};
    return pending_;
}

std::optional<HistoryRequest> HistoryView::next()
{
    if (!canNext())
        return std::nullopt;
    pending_ = HistoryRequest{generation_, ++request_number_, boundary()};
    return pending_;
}

void HistoryView::close()
{
    ++generation_;
    open_ = false;
    pending_.reset();
    rows_.clear();
    error_.clear();
    page_number_ = 0;
    end_ = false;
}

bool HistoryView::apply(HistoryPage page)
{
    if (!open_ || pending_ != page.request)
        return false;
    pending_.reset();
    error_ = std::move(page.error);
    if (error_.empty()) {
        end_ = page.rows.size() < history_page_size;
        // An empty continuation confirms the end without replacing the visible page.
        if (!page.request.before || !page.rows.empty()) {
            rows_ = std::move(page.rows);
            page_number_ = page.request.number;
        }
    }
    return true;
}

bool HistoryView::canNext() const noexcept
{
    return open_ && !loading() && !end_ && !rows_.empty();
}

std::optional<std::int64_t> HistoryView::boundary() const noexcept
{
    if (rows_.empty())
        return std::nullopt;
    return rows_.back().id;
}

} // namespace peregon
