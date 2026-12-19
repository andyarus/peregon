#pragma once

#include "frame.h"

#include <QByteArray>

#include <chrono>
#include <functional>
#include <vector>

namespace measure {

using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;
enum class Mode { baseline, load, dynamic, history, outage };
// Keep sending at 10 Hz after recovery through at least second six.
inline constexpr unsigned outageFrames = 32;
inline constexpr int lostImage = -2;

struct Sent {
    Time started;
    pg_frame fields;
};

struct Reply {
    Time started, finished;
    QByteArray body;
    Clock::duration writeOffset{};
};

// begin is position zero, ten seconds after UDP warm-up starts.
std::vector<Sent> transmit(quint16 udpPort, Time begin, Mode mode);
std::vector<Sent> transmitOutage(quint16 udpPort, const std::function<Time(unsigned)> &due);
std::vector<Reply> pollStatus(quint16 httpPort, Time begin, int count);

} // namespace measure
