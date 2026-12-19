#include "panel_run.hpp"

#include <QCoreApplication>
#include <QQuickItem>

#include <utility>

PanelRun::PanelRun(std::uint16_t session, peregon::RunId run, QString file, quint16 port,
                   peregon::WriteObserver observer, Presentation::Clock clock)
    : clock_(std::move(clock)), model_(session, run), status_{false, port, {}},
      published_(model_.snapshot()), window_([this] {
          if (!history_.status().closing) {
              model_.advance(clock_());
              publish();
          }
      }, clock_), history_(std::move(file), std::move(observer))
{
    model_.onEvent([this](const peregon::Event &event) { history_.record(event); });
    window_.allowClose = [this] { return closeRequested(); };
    QObject::connect(&history_, &HistorySession::initialized, &window_, [this] { openInput(); });
    QObject::connect(&history_, &HistorySession::viewChanged, &window_, [this] { publish(true); });
    QObject::connect(&history_, &HistorySession::handlingReply, &window_, [this] {
        model_.advance(clock_());
    });
    QObject::connect(&history_, &HistorySession::serviceReply, &window_, [this] {
        if (!history_.status().closing)
            model_.advance(clock_());
        publish(true);
    });
    QObject::connect(&history_, &HistorySession::drained, &window_, [this] {
        publish(true);
        if (!status_.storage.unsaved)
            QMetaObject::invokeMethod(&window_, [this] { window_.close(); }, Qt::QueuedConnection);
    });
}

void PanelRun::start()
{
    history_.start();
}

void PanelRun::openInput()
{
    status_.storage = history_.status();
    source_ = std::make_unique<peregon::UdpSource>(quint16(status_.port), clock_);
    status_.open = source_->isOpen();
    if (status_.open)
        status_.port = source_->port();
    status_.error = source_->errorString();
    if (!window_.start(model_, status_) ||
        !QObject::connect(window_.scene().rootObject(), SIGNAL(historyAction(QString)),
                          &history_, SLOT(historyAction(QString)))) {
        history_.shutdown();
        QCoreApplication::exit(1);
        return;
    }
    if (status_.open) {
        loop_ = std::make_unique<peregon::InputLoop>(*source_, model_, clock_, [this] { publish(); });
        source_->onReady(*loop_, [this] { loop_->notify(); });
    }
    window_.show();
}

void PanelRun::publish(bool updateView)
{
    const auto &storage = history_.status();
    if (!storage.closing && (published_ != model_.snapshot() || (loop_ && stats_ != loop_->stats())
                            || status_.storage.unsaved != storage.unsaved)) {
        published_ = model_.snapshot();
        if (loop_)
            stats_ = loop_->stats();
        ++status_.revision;
    } else if (!updateView) {
        return;
    }
    status_.storage = storage;
    window_.publish(model_, stats_, status_);
}

bool PanelRun::closeRequested()
{
    if (history_.status().done)
        return !history_.status().unsaved || window_.finalStatusShown();
    if (!history_.status().closing) {
        if (loop_)
            loop_->stop();
        source_->close();
        history_.shutdown();
        publish(true);
    }
    return false;
}
