#pragma once

#include "history_session.hpp"
#include "input_loop.hpp"
#include "presentation.hpp"
#include "udp_source.hpp"
#include "status_server.hpp"

#include <memory>
#include <utility>

// All callbacks into the trip model execute on the main thread.
class PanelRun final {
public:
    PanelRun(std::uint16_t session, peregon::RunId run, QString file, quint16 port = 45454,
             peregon::WriteObserver observer = {},
             Presentation::Clock clock = std::chrono::steady_clock::now,
             std::optional<quint16> httpPort = std::nullopt);
    void start();
    void observeQueue(peregon::QueueObserver observer) { history_.observeQueue(std::move(observer)); }
    void onAccepted(std::function<void(std::uint32_t, peregon::InputTime)> observer)
    {
        model_.onAccepted(std::move(observer));
    }
    void onAccess(std::function<void(bool)> trace)
    {
        if (http_)
            http_->observeAccess(std::move(trace));
    }
    void onWrite(std::function<void(const peregon::Event &, bool)> observer)
    {
        history_.observedWrite = std::move(observer);
    }
    void onRead(std::function<void(const peregon::HistoryRequest &)> observer)
    {
        history_.observedRead = std::move(observer);
    }
    Presentation &window() { return window_; }
    const peregon::StatusServer *httpServer() const { return http_.get(); }
    quint16 httpPort() const { return httpPort_; }
    quint16 port() const { return source_ ? source_->port() : 0; }

private:
    void openInput();
    void publishHttp();
    void publish(bool updateView = false);
    bool closeRequested();
    void finishClose();

    Presentation::Clock clock_;
    peregon::TripModel model_;
    PanelSourceStatus status_;
    peregon::TripSnapshot published_;
    peregon::InputStats stats_;
    std::unique_ptr<peregon::UdpSource> source_;
    std::unique_ptr<peregon::InputLoop> loop_;
    Presentation window_;
    HistorySession history_;
    std::unique_ptr<peregon::StatusServer> http_;
    quint16 httpPort_{};
    bool httpStopped_{true};
};
