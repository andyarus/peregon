#pragma once

#include "dispatcher.hpp"

#include <QString>

class QQuickView;

struct PanelSourceStatus {
    bool open{};
    unsigned port{45454};
    QString error;
    std::uint64_t revision{};
};

[[nodiscard]] bool load_panel(QQuickView &view, const peregon::TripSnapshot &snapshot,
                              const peregon::InputStats &stats = {},
                              const PanelSourceStatus &source = {},
                              const std::deque<peregon::Event> &journal = {});
void update_panel(QQuickView &view, const peregon::TripSnapshot &snapshot,
                  const peregon::InputStats &stats = {},
                  const PanelSourceStatus &source = {},
                  const std::deque<peregon::Event> &journal = {});
