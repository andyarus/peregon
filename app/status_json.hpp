#pragma once

#include "panel.hpp"

#include <QByteArray>

// Encode a detached telemetry revision. Journal entries and local file paths stay private.
[[nodiscard]] QByteArray statusJson(const peregon::TripSnapshot &trip,
                                    const peregon::InputStats &input,
                                    const PanelSourceStatus &source);
