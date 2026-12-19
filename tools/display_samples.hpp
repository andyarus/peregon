#pragma once

#include "load_input.hpp"

#include <QHash>
#include <QImage>

namespace measure {

pg_frame expectedFrame(unsigned number, Mode mode);

// Match the entire instrument and alarm area of a transferred image,
// excluding only the running age label. Unknown combinations have no key.
class DisplaySamples {
public:
    explicit DisplaySamples(Mode mode, QSize size, unsigned last = 700);
    [[nodiscard]] int recognize(const QImage &pixels) const;

    [[nodiscard]] bool cardMatches(const QImage &pixels) const;

private:
    mutable bool reported_{};
    QSize size_;
    QRect heading_;
    QImage card_;
    QHash<QByteArray, int> index_;
};

} // namespace measure
