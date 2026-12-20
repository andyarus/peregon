#include "history_session.hpp"
#include "event_card.hpp"

#include <QStringList>

#include <utility>

HistorySession::HistorySession(QString file, peregon::WriteObserver observe)
    : worker_(std::move(file), {
          [this](const QString &error) {
              available_ = error.isEmpty();
              status_.sqliteStatus = available_ ? QStringLiteral("Готово")
                  : QStringLiteral("Ошибка открытия · ") + error;
              if (!available_)
                  status_.warning = QStringLiteral("История SQLite недоступна");
              updateView();
              if (!status_.closing)
                  emit initialized();
          },
          [this](const peregon::Event &event, const QString &error) {
              if (!status_.closing)
                  emit handlingReply();
              --pending_;
              if (!error.isEmpty()) {
                  writeError_ = QStringLiteral("Ошибка записи · ") + error;
                  lost();
              } else if (observedWrite) {
                  observedWrite(event, true);
              }
              emit serviceReply();
              complete();
          },
          [this](peregon::HistoryPage page) {
              if (status_.closing)
                  return;
              emit handlingReply();
              if (view_.apply(std::move(page)))
                  updateView();
              emit serviceReply();
          }}, std::move(observe))
{
    connect(&worker_, &QThread::finished, this, [this] {
        worker_.wait();
        stopped_ = true;
        complete();
    }, Qt::QueuedConnection);
}

void HistorySession::start()
{
    worker_.start();
}

void HistorySession::lost()
{
    ++status_.unsaved;
    if (available_) {
        QStringList causes;
        if (overflow_)
            causes << QStringLiteral("Переполнение очереди записи");
        if (!writeError_.isEmpty())
            causes << writeError_;
        status_.sqliteStatus = causes.join(QStringLiteral(" · "));
    }
    status_.warning = available_ ? QStringLiteral("Не сохранено событий · %1").arg(status_.unsaved)
                                 : QStringLiteral("История SQLite недоступна · Не сохранено событий · %1")
                                       .arg(status_.unsaved);
}

void HistorySession::record(const peregon::Event &event)
{
    if (!available_) {
        lost();
    } else if (!worker_.enqueue(event)) {
        overflow_ = true;
        lost();
    } else {
        ++pending_;
        if (observedWrite)
            observedWrite(event, false);
    }
}

void HistorySession::historyAction(const QString &action)
{
    if (!available_ || status_.closing)
        return;
    std::optional<peregon::HistoryRequest> request;
    if (action == QStringLiteral("close"))
        view_.close();
    else {
        if (action == QStringLiteral("open"))
            request = view_.open();
        else if (action == QStringLiteral("next"))
            request = view_.next();
        else if (action == QStringLiteral("refresh"))
            request = view_.refresh();
        if (!request)
            return;
    }
    worker_.request(request);
    if (request && observedRead)
        observedRead(*request);
    updateView();
    emit viewChanged();
}

void HistorySession::updateView()
{
    if (page_ != view_.pageNumber()) {
        page_ = view_.pageNumber();
        cards_.clear();
        for (const auto &row : view_.rows())
            cards_.append(peregon::eventCard(row.event));
    }
    status_.history = {
        {QStringLiteral("available"), available_},
        {QStringLiteral("open"), view_.isOpen()},
        {QStringLiteral("rows"), cards_},
        {QStringLiteral("page"), QString::number(page_)},
        {QStringLiteral("generation"), QString::number(view_.generation())},
        {QStringLiteral("loading"), view_.loading()},
        {QStringLiteral("error"), QString::fromStdString(view_.error())},
        {QStringLiteral("canNext"), view_.canNext()},
        {QStringLiteral("end"), view_.atEnd()},
    };
}

void HistorySession::shutdown()
{
    if (!status_.closing) {
        status_.closing = true;
        view_.close();
        updateView();
        worker_.finishWrites();
        complete();
    }
}

void HistorySession::complete()
{
    if (status_.closing && stopped_ && pending_ == 0 && !status_.done) {
        status_.done = true;
        emit drained();
    }
}
