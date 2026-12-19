#pragma once

#include "load_input.hpp"
#include "trip.hpp"

#include <QHash>
#include <QImage>

namespace measure {

pg_frame expectedFrame(unsigned number, Mode mode);

// The connection in the measured run will be row 120, the alarm row 121.
peregon::Event historySeed(unsigned id);
bool connectionCard(Mode mode, QSize size);

// Match the entire instrument and alarm area of a transferred image,
// excluding only the running age label. Unknown combinations have no key.
class DisplaySamples {
public:
    explicit DisplaySamples(Mode mode, QSize size, unsigned last = 700);
    [[nodiscard]] int recognize(const QImage &pixels, bool day = false) const;

    [[nodiscard]] bool cardMatches(const QImage &pixels, bool day = false) const;

private:
    mutable bool reported_{};
    QSize size_;
    QRect heading_;
    QImage card_, dayCard_;
    QHash<QByteArray, int> dayIndex_;
    QHash<QByteArray, int> index_;
};

} // namespace measure
