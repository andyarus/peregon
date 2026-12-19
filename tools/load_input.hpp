#pragma once

#include "frame.h"

#include <QByteArray>

#include <chrono>
#include <vector>

namespace measure {

using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;
enum class Mode { baseline, load, dynamic };

struct Sent {
    Time started;
    pg_frame fields;
};

struct Reply {
    Time started, finished;
    QByteArray body;
};

// begin is position zero, ten seconds after UDP warm-up starts.
std::vector<Sent> transmit(quint16 udpPort, Time begin, Mode mode);
std::vector<Reply> pollStatus(quint16 httpPort, Time begin);

} // namespace measure
