#include "history_view.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace {
using namespace peregon;

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "history_view_test.cpp:%d: %s\n", __LINE__, #condition); \
    std::exit(EXIT_FAILURE); \
} } while (false)

HistoryPage page(HistoryRequest request, std::int64_t newest, std::int64_t oldest)
{
    HistoryPage result{request, {}, {}};
    for (auto id = newest; id >= oldest; --id) {
        Event event{};
        event.sequence = static_cast<std::uint64_t>(id + 1000);
        result.rows.push_back({id, event});
    }
    return result;
}

void pagination()
{
    HistoryView view;
    CHECK(!view.isOpen() && !view.refresh() && !view.next());
    const auto first = view.open().value();
    CHECK(!first.before && view.loading() && !view.next());
    CHECK(view.apply(page(first, 120, 71)));
    CHECK(view.rows().size() == 50 && view.rows().back().event.sequence == 1071);
    CHECK(!view.atEnd() && view.canNext() && view.boundary() == 71);
    const auto second = view.next().value();
    CHECK(second.before == 71 && second.generation == first.generation);
    CHECK(view.loading() && !view.next() && view.boundary() == 71);
    CHECK(view.apply(page(second, 70, 21)));
    CHECK(view.rows().size() == 50 && view.rows().front().id == 70);
    CHECK(view.boundary() == 21 && view.pageNumber() == second.number);
    const auto last = view.next().value();
    CHECK(last.before == 21 && view.apply(page(last, 20, 1)));
    CHECK(view.rows().size() == 20 && view.boundary() == 1);
    CHECK(view.atEnd() && !view.next());
}

void empty_pages()
{
    HistoryView view;
    CHECK(view.apply({view.open().value(), {}, {}}));
    CHECK(view.atEnd() && view.rows().empty() && !view.boundary() && !view.next());
    const auto full = view.refresh().value();
    CHECK(!full.before && view.apply(page(full, 50, 1)));
    CHECK(view.apply({view.next().value(), {}, {}}));
    CHECK(view.atEnd() && !view.next() && view.pageNumber() == full.number);
    CHECK(view.rows().size() == 50 && view.boundary() == 1);
    const auto refresh = view.refresh().value();
    CHECK(view.rows().size() == 50 && view.boundary() == 1 && !view.next());
    CHECK(view.apply({refresh, {}, {}}));
    CHECK(view.rows().empty() && !view.boundary() && view.atEnd() && !view.next());
    CHECK(view.pageNumber() == refresh.number);
}

void retry_reads()
{
    HistoryView view;
    const auto first = view.open().value();
    CHECK(view.apply(page(first, 120, 71)));
    const auto failed = view.next().value();
    CHECK(view.apply({failed, {{70, {}}}, "read failed"}));
    CHECK(view.error() == "read failed" && !view.loading() && view.canNext());
    CHECK(view.rows().front().id == 120 && view.boundary() == 71);
    CHECK(view.pageNumber() == first.number && !view.apply(page(failed, 70, 21)));
    const auto retry = view.next().value();
    CHECK(retry.before == 71 && retry.number > failed.number);
    CHECK(!view.apply({failed, {}, "duplicate"}) && view.loading());
    CHECK(view.error() == "read failed" && view.apply(page(retry, 70, 21)));
    CHECK(view.error().empty() && view.boundary() == 21);

    const auto refresh = view.refresh().value();
    CHECK(!refresh.before && refresh.generation != retry.generation && !view.next());
    CHECK(view.apply({refresh, {}, "refresh failed"}));
    CHECK(view.rows().front().id == 70 && view.boundary() == 21);
    CHECK(view.pageNumber() == retry.number && view.error() == "refresh failed");
    const auto restart = view.refresh().value();
    CHECK(!restart.before && view.apply(page(restart, 121, 72)));
    CHECK(view.error().empty() && view.boundary() == 72);
    CHECK(view.next().value().before == 72);
}

void stale_replies()
{
    HistoryView view;
    const auto old = view.open().value();
    const auto current = view.refresh().value();
    CHECK(current.generation != old.generation && current.number > old.number);
    CHECK(!view.apply(page(old, 120, 71)) && !view.apply({old, {}, "stale"}));
    CHECK(!view.apply({{old.generation, current.number, {}}, {}, "wrong generation"}));
    CHECK(!view.apply({{current.generation, current.number, 71}, {}, "wrong boundary"}));
    CHECK(view.loading() && view.rows().empty() && view.error().empty());
    CHECK(view.apply(page(current, 121, 72)));
    CHECK(!view.apply({current, {}, "duplicate"}) && !view.apply(page(old, 120, 71)));
    CHECK(view.boundary() == 72 && view.error().empty() && !view.loading());

    const auto interrupted = view.next().value();
    view.close();
    CHECK(!view.isOpen() && !view.loading() && !view.boundary() && !view.pageNumber());
    CHECK(view.generation() != interrupted.generation && !view.apply(page(interrupted, 71, 22)));
    const auto closed = view.generation();
    const auto reopened = view.open().value();
    CHECK(reopened.generation != closed && reopened.number > interrupted.number);
    CHECK(!view.apply({interrupted, {}, "late"}) && view.loading());
    CHECK(view.apply(page(reopened, 122, 73)));
    CHECK(!view.apply(page(interrupted, 71, 22)) && !view.apply({old, {}, "late"}));
    CHECK(view.boundary() == 73 && view.error().empty() && view.isOpen());
}
} // namespace

int main()
{
    pagination();
    empty_pages();
    retry_reads();
    stale_replies();
}
