#pragma once

#include "trip.hpp"

#include <QVariantMap>

namespace peregon {

// A detached description, solely from the transition's recorded facts.
[[nodiscard]] QVariantMap eventCard(const Event &event);

} // namespace peregon
