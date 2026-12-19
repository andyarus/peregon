#pragma once

#include "history_session.hpp"
#include "input_loop.hpp"
#include "presentation.hpp"
#include "udp_source.hpp"

#include <memory>

// All callbacks into the trip model execute on the main thread.
class PanelRun final {
public:
    PanelRun(std::uint16_t session, peregon::RunId run, QString file, quint16 port = 45454,
             peregon::WriteObserver observer = {},
             Presentation::Clock clock = std::chrono::steady_clock::now);
    void start();
    Presentation &window() { return window_; }
    quint16 port() const { return source_ ? source_->port() : 0; }

private:
    void openInput();
    void publish(bool updateView = false);
    bool closeRequested();

    Presentation::Clock clock_;
    peregon::TripModel model_;
    PanelSourceStatus status_;
    peregon::TripSnapshot published_;
    peregon::InputStats stats_;
    std::unique_ptr<peregon::UdpSource> source_;
    std::unique_ptr<peregon::InputLoop> loop_;
    Presentation window_;
    HistorySession history_;
};
