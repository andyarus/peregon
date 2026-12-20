#pragma once

#include "panel.hpp"

#include <QBackingStore>
#include <QQuickView>
#include <QWindow>

#include <functional>

// Only the raster window is visible. Qt Quick prepares the complete next
// image off screen. All rendering and transfers run on the GUI thread.
class Presentation final : public QWindow {
public:
    using Clock = std::function<peregon::InputTime()>;
    explicit Presentation(std::function<void()> recheck,
                          Clock clock = std::chrono::steady_clock::now);
    bool start(const peregon::TripModel &, const PanelSourceStatus &);
    void publish(const peregon::TripModel &, const peregon::InputStats &,
                 const PanelSourceStatus &);
    void stop();
    std::function<bool()> allowClose;
    // Optional bench observer. The time is sampled after the real backing-store flush.
    std::function<void(peregon::InputTime, const QImage &)> transferred;
    std::function<void(const peregon::TripSnapshot &, const peregon::InputStats &,
                       const PanelSourceStatus &)> presentedState;
    QQuickView &scene() { return view_; }
    [[nodiscard]] bool finalStatusShown() const { return finalShown_; }
    [[nodiscard]] std::uint64_t transfers() const { return transfers_; }

protected:
    bool event(QEvent *) override;
    void resizeEvent(QResizeEvent *) override;
    void exposeEvent(QExposeEvent *) override;

private:
    void redraw();
    friend struct PresentationTrial;
    void transfer(const std::function<void(const QImage &)> &prepared = {});
    void requestRecheck();

    QQuickView view_;
    QBackingStore store_;
    std::function<void()> recheck_;
    Clock now_;
    std::optional<peregon::InputTime> deadline_;
    std::uint64_t generation_{};
    std::uint64_t transfers_{};
    bool finalReady_{};
    bool finalShown_{};
    bool pending_{};
    bool stopped_{true};
};
