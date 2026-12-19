#pragma once

#include "history_view.hpp"

#include <QSqlDatabase>
#include <QString>

#include <functional>

namespace peregon {

enum class WriteStep { inserted, evicted, committed };
using WriteObserver = std::function<bool(WriteStep)>;

// Each instance lives entirely on the thread that opens the connection.
class HistoryStore {
public:
    HistoryStore() = default;
    HistoryStore(const HistoryStore &) = delete;
    HistoryStore &operator=(const HistoryStore &) = delete;
    ~HistoryStore();

    [[nodiscard]] QString open(const QString &file);
    [[nodiscard]] QString append(const Event &, const WriteObserver &observe = {});
    [[nodiscard]] HistoryPage read(HistoryRequest);

private:
    [[nodiscard]] QString ensureOpen();
    QString connection_;
    QSqlDatabase database_;
};

} // namespace peregon
