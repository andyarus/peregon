#pragma once

#include "dispatcher.hpp"
#include "storage_status.hpp"

#include <QString>

class QQuickView;

struct PanelSourceStatus {
    bool open{};
    unsigned port{45454};
    QString error;
    std::uint64_t revision{};
    StorageStatus storage;
    QString httpStatus{QStringLiteral("Отключено")};
    bool httpFailed{};
    peregon::LinkQuality quality{};
};

[[nodiscard]] bool load_panel(QQuickView &view, const peregon::TripSnapshot &snapshot,
                              const peregon::InputStats &stats = {},
                              const PanelSourceStatus &source = {},
                              const std::deque<peregon::Event> &journal = {});
void update_panel(QQuickView &view, const peregon::TripSnapshot &snapshot,
                  const peregon::InputStats &stats = {},
                  const PanelSourceStatus &source = {},
                  const std::deque<peregon::Event> &journal = {});
