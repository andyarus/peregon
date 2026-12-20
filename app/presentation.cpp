#include "presentation.hpp"

#include <QCoreApplication>
#include <QEvent>
#include <QPainter>
#include <QQuickItem>
#include <QResizeEvent>

#include <utility>

Presentation::Presentation(std::function<void()> recheck, Clock clock)
    : store_(this), recheck_(std::move(recheck)), now_(std::move(clock))
{
    setMinimumSize({1024, 720});
    resize(1280, 720);
}

bool Presentation::start(const peregon::TripModel &model, const PanelSourceStatus &source)
{
    const auto &initial = model.snapshot();
    if (!load_panel(view_, initial, {}, source, model.journal()))
        return false;
    view_.rootObject()->setProperty("trackTransfers", true);
    view_.resize(size());
    view_.create();
    setTitle(view_.title());
    stopped_ = false;
    publish(model, {}, source);
    return true;
}

void Presentation::publish(const peregon::TripModel &model, const peregon::InputStats &stats,
                           const PanelSourceStatus &source)
{
    if (stopped_)
        return;
    const auto &state = model.snapshot();
    deadline_.reset();
    if (!source.storage.closing && state.connection == peregon::Connection::live)
        deadline_ = model.lastAccepted().value() + peregon::freshness_limit;
    finalReady_ = source.storage.done;
    update_panel(view_, state, stats, source, model.journal());
    if (presentedState)
        presentedState(state, stats, source);
    redraw();
}

void Presentation::redraw()
{
    ++generation_;
    if (!stopped_ && isExposed())
        requestUpdate();
}

void Presentation::requestRecheck()
{
    if (pending_ || stopped_)
        return;
    pending_ = true;
    QMetaObject::invokeMethod(this, [this] {
        pending_ = false;
        if (!stopped_) {
            recheck_(); // Check the current frame, never reapply an old one.
            redraw();
        }
    }, Qt::QueuedConnection);
}

void Presentation::transfer(const std::function<void(const QImage &)> &prepared)
{
    if (stopped_ || !isExposed() || size().isEmpty())
        return;
    const auto version = generation_;
    const auto deadline = deadline_;
    const auto pixels = view_.grabWindow();
    if (stopped_ || version != generation_ || !isExposed())
        return;
    if (pixels.isNull()) {
        requestUpdate();
        return;
    }

    const QRegion area(QRect(QPoint(), size()));
    store_.resize(size());
    store_.beginPaint(area);
    {
        QPainter painter(store_.paintDevice());
        painter.drawImage(QRect(QPoint(), size()), pixels);
    }
    QImage observed;
    if (transferred && store_.paintDevice()->devType() == QInternal::Image)
        observed = static_cast<QImage *>(store_.paintDevice())->copy();
    store_.endPaint();
    if (prepared)
        prepared(observed); // Test-only pause with the complete buffer, before admission.

    // Reject the entire prepared buffer, including redraws of the same data.
    if (stopped_ || version != generation_ || !isExposed())
        return;
    if (deadline && now_() >= *deadline) {
        requestRecheck();
        return;
    }
    store_.flush(area);
    if (transferred)
        transferred(now_(), observed);
    finalShown_ = finalReady_;
    ++transfers_;
    QMetaObject::invokeMethod(view_.rootObject(), "framePresented", Qt::DirectConnection);
}

bool Presentation::event(QEvent *event)
{
    switch (event->type()) {
    case QEvent::UpdateRequest:
        transfer();
        return true;
    case QEvent::MouseButtonPress:
    case QEvent::MouseButtonRelease:
    case QEvent::MouseButtonDblClick:
    case QEvent::MouseMove:
    case QEvent::Wheel:
        if (!stopped_) {
            QCoreApplication::sendEvent(&view_, event);
            redraw();
        }
        return true;
    case QEvent::Close:
        if (allowClose && !allowClose()) {
            event->ignore();
            return true;
        }
        stop();
        break;
    default:
        break;
    }
    return QWindow::event(event);
}

void Presentation::exposeEvent(QExposeEvent *)
{
    redraw();
}

void Presentation::resizeEvent(QResizeEvent *)
{
    view_.resize(size());
    if (view_.rootObject())
        view_.rootObject()->setSize(QSizeF(size()));
    redraw();
}

void Presentation::stop()
{
    stopped_ = true;
    ++generation_;
}
