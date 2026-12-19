// T-19 through T-21. Exercise the application's UDP, SQLite, window and QML bindings.
#include "panel_run.hpp"
#include "source_fixture.hpp"

#include <QDateTime>
#include <QDeadlineTimer>
#include <QEvent>
#include <QFont>
#include <QGuiApplication>
#include <QHostAddress>
#include <QImage>
#include <QJSValue>
#include <QNetworkProxy>
#include <QQuickItem>
#include <QSemaphore>
#include <QSGRendererInterface>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTest>
#include <QTimeZone>
#include <QUdpSocket>
#include <QWheelEvent>
#include <QtEndian>

#include <atomic>
#include <chrono>
#include <functional>
#include <iterator>
#include <optional>
#include <source_location>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace fixture;
using enum EventType;
using std::chrono::milliseconds;

void until(auto done, std::source_location from = std::source_location::current())
{
    QDeadlineTimer deadline(8000);
    while (!done()) {
        if (deadline.hasExpired()) {
            std::fprintf(stderr, "selection test timed out at line %u\n", unsigned(from.line()));
            std::exit(EXIT_FAILURE);
        }
        QTest::qWait(2);
    }
}

// Independent wire fixtures for session 1. CRCs use binascii.crc_hqx(payload, 0xffff).
struct Frame {
    unsigned number;
    FrameFacts facts;
    const char *wire;
};

constexpr Frame frames[]{
    {40, {590, 60, false}, "5047010000000028024e003cffe701e00c1c03520001b5d8"},
    {41, {610, 60, true}, "50470101000000290262003cffe701e00c1c03520001e6a4"},
    {42, {590, 60, false}, "504701000000002a024e003cffe701e00c1c03520001f801"},
    {43, {601, 61, false}, "504701000000002b0259003dffe701e00c1c035200015208"},
    {44, {601, 60, false}, "504701000000002c0259003cffe701e00c1c03520001f2d6"},
    {45, {601, 61, false}, "504701000000002d0259003dffe701e00c1c035200018463"},
    {46, {600, 61, false}, "504701000000002e0258003dffe701e00c1c035200012225"},
    {47, {1, 2, true}, "504701010000002f00010002ffe701e00c1c03520001d22d"},
    {48, {0, 2, true}, "504701010000003000000002ffe701e00c1c035200018616"},
    {49, {3, 2, true}, "504701010000003100030002ffe701e00c1c03520001e74f"},
    {50, {0, 2, false}, "504701000000003200000002ffe701e00c1c0352000115d0"},
    {51, {122, 12, false}, "5047010000000033007a000cffe701e00c1c0352000108c6"},
    {52, {122, 14, false}, "5047010000000034007a000effe701e00c1c03520001d0e2"},
    {53, {428, 60, false}, "504701000000003501ac003cffe701e00c1c035200012c24"},
};

struct Transition {
    EventType type;
    unsigned frame;
    milliseconds age{};
};

constexpr Transition expected[]{
    {connected, 40}, {doors_on, 41}, {speed_on, 41}, {doors_off, 42}, {speed_off, 42},
    {speed_on, 44}, {speed_off, 46}, {doors_on, 47}, {doors_off, 48},
    {doors_on, 49}, {doors_off, 50}, {lost, 50, 1500ms}, {restored, 51}, {speed_on, 51},
    {lost, 51, 1505ms}, {restored, 52}, {speed_off, 52}
};

struct Card {
    QString key;
    QString title;
    QString body;
};

// Do not use eventCard as the oracle. Derive the full displayed copy from
// the fixture's facts and the recorded UTC, including each reason and check.
Card cardFor(const Event &e)
{
    CHECK(e.run_id == RunId{1} || e.run_id == RunId{2});
    Card card;
    card.key = (e.run_id == RunId{1} ? QStringLiteral("01000000-0000-0000-0000-000000000000/")
                                     : QStringLiteral("02000000-0000-0000-0000-000000000000/"))
               + QString::number(e.sequence);
    const auto ms = std::chrono::floor<milliseconds>(e.utc.time_since_epoch()).count();
    const auto utc = QDateTime::fromMSecsSinceEpoch(ms, QTimeZone::UTC)
                         .toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss.zzz'Z'"));
    card.body = QStringLiteral("Сеанс %1 · кадр %2\nUTC %3\n").arg(e.session).arg(e.frame_number).arg(utc);
    QString reason, check;
    if (e.type == lost) {
        const auto age = std::get<LossFacts>(e.facts).age;
        card.body += QStringLiteral("Возраст %1 мс · порог 1500 мс").arg(age.count());
        card.title = "Потеря связи";
        reason = "Истёк срок ожидания следующего принятого кадра. Причина на уровне оборудования неизвестна.";
        check = "Проверьте отправку симулятора, адрес, сеанс и счётчики отказов приёма.";
    } else {
        const auto &f = std::get<FrameFacts>(e.facts);
        card.body += QStringLiteral("Скорость %1,%2 км/ч · лимит %3 км/ч · двери %4")
            .arg(f.speed_tenths_kmh / 10).arg(f.speed_tenths_kmh % 10).arg(f.speed_limit_kmh)
            .arg(f.doors_open ? "открыты" : "закрыты");
        switch (e.type) {
        case connected:
            card.title = "Подключение";
            reason = "Первый принятый кадр сеанса.";
            check = "Сверьте номер сеанса с симулятором.";
            break;
        case restored:
            card.title = "Связь восстановлена";
            reason = "После потери связи принят новый допустимый кадр.";
            check = "Сверьте номер кадра и убедитесь, что поток продолжается.";
            break;
        case doors_on:
            card.title = "Двери открыты в движении";
            reason = "Скорость выше нуля при открытых дверях.";
            check = "Сверьте флаг дверей и скорость в сценарии.";
            break;
        case doors_off:
            card.title = "Тревога дверей снята";
            if (f.speed_tenths_kmh) {
                reason = "Двери закрылись во время движения.";
                check = "Проверьте флаг закрытия дверей в сценарии.";
            } else if (f.doors_open) {
                reason = "Поезд остановился с открытыми дверями.";
                check = "Проверьте нулевую скорость в сценарии.";
            } else {
                reason = "Двери закрылись, скорость стала нулевой.";
                check = "Сверьте закрытие дверей и нулевую скорость в сценарии.";
            }
            break;
        case speed_on:
            card.title = "Превышение скорости";
            reason = "Скорость выше лимита в этом кадре.";
            check = "Сверьте скорость и заданный лимит в сценарии.";
            break;
        case speed_off:
            card.title = "Скорость в норме";
            reason = QStringLiteral("Скорость не выше порога снятия %1,0 км/ч. Это лимит кадра минус 1,0 км/ч.")
                         .arg(f.speed_limit_kmh - 1);
            check = QStringLiteral("Сверьте лимит и порог снятия %1,0 км/ч.").arg(f.speed_limit_kmh - 1);
            break;
        case lost:
            CHECK(false);
        }
    }
    card.body += "\n\n" + reason + "\n\nПроверка стенда. " + check;
    return card;
}

struct Panel {
    InputTime now{};
    TripSnapshot trip{};
    PanelSourceStatus status;
    std::vector<Event> queued, saved;
    std::vector<HistoryRequest> reads;
    std::vector<QVariantMap> publications;
    PanelRun run;
    Presentation &window;
    QQuickItem *root{};
    // During a complete walk of a stable list even intermediate transfers
    // must retain the previous selection until the next mouse release.
    std::optional<Card> chosen;
    int chosenIndex{-1};

    Panel(const QString &file, bool restart = false, WriteObserver observe = {},
          QueueObserver queue = {})
        : run(restart ? 2 : 1, RunId{std::uint8_t(restart ? 3 : 1)}, file, 0,
              std::move(observe), [this] { return now; }), window(run.window())
    {
        run.observeQueue(std::move(queue));
        run.onWrite([this](const auto &event, bool ok) { (ok ? saved : queued).push_back(event); });
        run.onRead([this](const auto &request) { reads.push_back(request); });
        window.presentedState = [this](const auto &state, const auto &, const auto &source) {
            trip = state;
            status = source;
            publications.push_back(source.storage.history);
        };
        run.start();
        until([&] { return run.port() && window.transfers(); });
        root = window.scene().rootObject();
        CHECK(!item("card")->isVisible());
    }

    QQuickItem *item(const char *name) const
    {
        auto *hit = root->findChild<QQuickItem *>(QString::fromLatin1(name));
        CHECK(hit);
        return hit;
    }

    QString text(const char *name) const
    {
        auto *label = item(name);
        if (!label->isVisible())
            std::fprintf(stderr, "Hidden label %s at selection %d\n", name, chosenIndex);
        CHECK(label->isVisible());
        return label->property("text").toString();
    }

    void render()
    {
        const auto before = window.transfers();
        window.requestUpdate();
        until([&] { return window.transfers() > before; });
    }

    void click(const char *name)
    {
        auto *target = item(name);
        CHECK(target->isEnabled() && target->isVisible());
        const auto point = target->mapToScene(target->boundingRect().center()).toPoint();
        CHECK(QRect(QPoint(), window.size()).contains(point));
        QTest::mouseClick(&window, Qt::LeftButton, Qt::NoModifier, point);
    }

    void read(const char *button, std::optional<std::int64_t> before)
    {
        const auto count = reads.size();
        click(button);
        CHECK(reads.size() == count + 1 && reads.back().before == before);
        if (count)
            CHECK(reads.back().number > reads[count - 1].number);
    }

    const QVariantMap &history() const { return status.storage.history; }

    void ready()
    {
        until([&] { return !history().value("loading").toBool(); });
        CHECK(history().value("open").toBool() && history().value("error").toString().isEmpty());
        CHECK(history().value("page").toULongLong() == reads.back().number);
        render();
    }

    QVariantList displayedRows() const
    {
        auto state = root->property("rows");
        if (state.metaType() == QMetaType::fromType<QJSValue>())
            state = state.value<QJSValue>().toVariant();
        return state.toList();
    }

    void emptyJournal(bool historical) const
    {
        bool found = false;
        for (auto *child : item("journal")->childItems()) {
            if (!child->isVisible())
                continue;
            CHECK(!child->property("itemIndex").isValid());
            if (child->property("text").toString() == (historical ? "История пуста" : "Текущий журнал пуст"))
                found = true;
        }
        CHECK(found && displayedRows().isEmpty());
        CHECK(!item("card")->isVisible() && root->property("selectedIndex").toInt() == -1);
        CHECK(item("historyRefresh")->isVisible() == historical);
        CHECK(item("historyNext")->isVisible() == historical);
        if (historical)
            CHECK(text("historyStatus") == "Конец истории" && !item("historyNext")->isEnabled());
    }

    void verify(const Card &card, int index, bool historical, bool scrolling = false) const
    {
        CHECK(text("cardKey") == card.key && text("cardTitle") == card.title);
        CHECK(text("cardOrigin") == (historical
            ? "История · На момент события · Копия при чтении" : "Текущий запуск · На момент события"));
        CHECK(text("cardBody") == card.body);
        CHECK(root->property("selectedIndex").toInt() == index);
        CHECK(item("outside")->isVisible() == (index < 0));
        if (index < 0)
            CHECK(text("outside") == (historical ? "Вне страницы" : "Вне текущего журнала"));
        int selected = 0;
        for (auto *row : item("journal")->childItems()) {
            if (!row->isVisible() || !row->property("itemIndex").isValid())
                continue;
            const bool match = row->property("itemIndex").toInt() == index;
            CHECK(row->property("selected").toBool() == match);
            selected += match;
        }
        CHECK(selected <= 1);
        if (!scrolling && index >= 0)
            CHECK(selected == 1);
    }

    QPoint scrollTo(int index, const Event &event)
    {
        auto *list = item("listGesture");
        const auto point = list->mapToScene(list->boundingRect().center()).toPoint();
        const int pitch = root->property("rowHeight").toInt();
        const int delta = qRound(root->property("offset").toReal()) - index * pitch;
        if (delta) {
            QWheelEvent wheel(point, window.mapToGlobal(point), {0, delta}, {0, delta < 0 ? -120 : 120},
                              Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
            QCoreApplication::sendEvent(&window, &wheel);
        }
        // A newly published journal may still be waiting for its first
        // transfer even when the requested row requires no scrolling.
        render();
        const auto y = (index + 0.5) * pitch - root->property("offset").toReal();
        CHECK(y > 0 && y < list->height());
        const auto target = list->mapToScene({20, y}).toPoint();
        const auto expected = cardFor(event);
        int hits = 0;
        for (auto *row : item("journal")->childItems()) {
            if (!row->isVisible() || !row->property("itemIndex").isValid()
                || !row->mapRectToScene(row->boundingRect()).contains(target))
                continue;
            ++hits;
            CHECK(row->property("itemIndex").toInt() == index);
            auto entry = row->property("entry");
            if (entry.metaType() == QMetaType::fromType<QJSValue>())
                entry = entry.value<QJSValue>().toVariant();
            CHECK(entry.toMap().value("key").toString() == expected.key);
            const auto name = QStringLiteral("diagnosticEvent%1").arg(row->property("index").toInt());
            auto *label = row->findChild<QQuickItem *>(name);
            CHECK(label && label->isVisible() && label->property("text").toString() ==
                  QStringLiteral("#%1 %2").arg(event.sequence).arg(expected.title));
        }
        CHECK(hits == 1);
        return target;
    }

    void choose(int index, const Event &event, bool historical)
    {
        const auto target = scrollTo(index, event);
        const auto expected = cardFor(event);
        QTest::mousePress(&window, Qt::LeftButton, Qt::NoModifier, target, 0);
        CHECK(item("listGesture")->property("pressedKey").toString() == expected.key);
        chosen = expected;
        chosenIndex = index;
        QTest::mouseRelease(&window, Qt::LeftButton, Qt::NoModifier, target, 0);
        render();
        verify(*chosen, index, historical);
    }

    void close()
    {
        window.transferred = {};
        window.close();
        if (status.storage.unsaved) {
            until([&] { return window.finalStatusShown(); });
            CHECK(text("shutdownUnsaved") ==
                  QStringLiteral("Несохранённых событий: %1").arg(status.storage.unsaved));
            window.close();
        }
        until([&] { return !window.isVisible(); });
    }
};

void inspectAll(Panel &panel, const std::vector<Event> &events, bool history)
{
    const auto revision = panel.status.revision;
    const auto total = panel.trip.accepted_frames;
    const auto reads = panel.reads.size();
    const auto queued = panel.queued.size();
    const auto source = panel.history();
    const auto alarm = panel.text("speedAlarm");
    const auto count = int(events.size());
    if (history) {
        CHECK(panel.history().value("rows").toList().size() == count);
        CHECK(panel.text("historyStatus") == "Конец истории");
    }
    CHECK(!panel.item("card")->isVisible());
    panel.window.transferred = [&](InputTime, const QImage &image) {
        CHECK(!image.isNull());
        if (panel.chosen)
            panel.verify(*panel.chosen, panel.chosenIndex, history, true);
        else
            CHECK(!panel.item("card")->isVisible());
    };
    for (int i = 0; i < count; ++i) {
        panel.choose(i, events[count - i - 1], history);
        if (i == 0) {
            const auto color = panel.root->property("color");
            panel.click("themeButton");
            panel.render();
            CHECK(panel.root->property("color") != color && panel.text("speedAlarm") == alarm);
            panel.verify(cardFor(events.back()), 0, history);
        }
    }
    panel.window.transferred = {};
    panel.click("screenButton");
    panel.render();
    CHECK(panel.item("overviewGesture")->isVisible() && !panel.item("card")->isVisible());
    CHECK(panel.text("speedAlarm") == alarm);
    panel.click("screenButton");
    panel.render();
    CHECK(panel.history() == source && panel.text("speedAlarm") == alarm);
    panel.verify(cardFor(events.front()), count - 1, history);
    panel.click("closeCard");
    panel.render();
    CHECK(!panel.item("card")->isVisible() && panel.root->property("selectedIndex").toInt() == -1);
    for (const char *name : {"cardKey", "cardTitle", "cardBody", "cardOrigin"})
        CHECK(panel.item(name)->property("text").toString().isEmpty());
    CHECK(panel.status.revision == revision && panel.trip.accepted_frames == total);
    CHECK(panel.reads.size() == reads && panel.queued.size() == queued);
}

std::vector<Event> record(const QString &file, bool rollback, bool keepSpeedAlarm = false)
{
    Panel panel(file, false, [rollback](WriteStep step) {
        return !rollback || step != WriteStep::inserted;
    });
    panel.click("screenButton");
    panel.render();
    auto readEmpty = [&] {
        panel.read("historySource", {});
        panel.ready();
        CHECK(panel.history().value("rows").toList().isEmpty());
        panel.emptyJournal(true);
        panel.click("historySource");
        panel.render();
    };
    panel.emptyJournal(false);
    readEmpty();
    panel.emptyJournal(false);

    QUdpSocket sender;
    sender.setProxy(QNetworkProxy{QNetworkProxy::NoProxy});
    // At 60.0 the speed alarm remains active. Stop after doors_off in this run.
    constexpr Frame atLimit{42, {600, 60, false}, "504701000000002a0258003cffe701e00c1c0352000161de"};
    const auto eventCount = keepSpeedAlarm ? 4u : std::size(expected);
    auto input = [&](unsigned n) -> const Frame & {
        return keepSpeedAlarm && n == 42 ? atLimit : frames[n - 40];
    };
    auto send = [&](unsigned n) {
        const auto bytes = QByteArray::fromHex(input(n).wire);
        CHECK(sender.writeDatagram(bytes, QHostAddress::LocalHost, panel.run.port()) == bytes.size());
    };
    unsigned last = 39;
    std::uint64_t between{};
    bool sawTransfer = false;
    panel.run.onAccepted([&](unsigned frame, InputTime at) {
        CHECK(frame == ++last && at == panel.now);
        if (frame == 41)
            between = panel.window.transfers();
        if (frame == 42) {
            CHECK(between && between == panel.window.transfers());
            CHECK(panel.trip.frame_number == 40);
        }
    });
    std::vector<Event> reference;
    for (const auto &frame : frames) {
        const auto n = frame.number;
        if (n == 41)
            continue; // Sent together with 42, without running the GUI event loop in between.
        if (n == 51 || n == 52) {
            // Keep the dispatcher's last service distinct from the last accepted frame.
            panel.now += 1200ms;
            until([&] { return panel.trip.age == 1200ms; });
        }
        const auto start = std::chrono::system_clock::now();
        if (n == 42) {
            panel.window.transferred = [&](InputTime, const QImage &image) {
                if (last < 41)
                    return;
                CHECK(!image.isNull() && last == 42 && panel.text("frame") == "42");
                CHECK(panel.text("speed") == (keepSpeedAlarm ? "60,0" : "59,0"));
                CHECK(panel.text("doorsAlarm").startsWith("✓"));
                CHECK(panel.text("speedAlarm").startsWith(keepSpeedAlarm ? "!" : "✓"));
                sawTransfer = true;
            };
            const auto pause = std::chrono::steady_clock::now();
            std::this_thread::sleep_until(pause + 100ms);
            send(41);
            std::this_thread::sleep_until(pause + 200ms);
            send(42);
            std::this_thread::sleep_until(pause + 250ms);
            panel.now += 250ms;
        } else {
            panel.now += n == 51 ? 300ms : n == 52 ? 305ms : 10ms;
            send(n);
        }
        until([&] { return last == n; });
        const auto end = std::chrono::system_clock::now();
        CHECK(panel.trip.frame_number == n && panel.trip.accepted_frames == n - 39);
        if (n == 45)
            CHECK(panel.trip.speed_alarm == Alarm::active);
        while (reference.size() < eventCount && expected[reference.size()].frame <= n) {
            const auto &step = expected[reference.size()];
            // A loss refers to the preceding frame but is raised with the next one.
            if (step.type == lost && step.frame == n)
                break;
            const auto i = reference.size();
            CHECK(i < panel.queued.size());
            const auto stamp = panel.queued[i].utc;
            CHECK(start <= stamp && stamp <= end);
            Event event{{1}, i + 1, 1, stamp, step.frame, step.type, input(step.frame).facts};
            if (step.type == lost)
                event.facts = LossFacts{step.age, 1500ms};
            checkEvent(panel.queued[i], event);
            reference.push_back(event);
        }
        CHECK(panel.queued.size() == reference.size());
        until([&] { return panel.saved.size() + panel.status.storage.unsaved == reference.size(); });
        CHECK(panel.status.storage.unsaved == (rollback ? reference.size() : 0));
        if (n == 40) {
            panel.render();
            CHECK(panel.text("frame") == "40" && panel.text("speed") == "59,0");
            CHECK(panel.text("doorsAlarm").startsWith("✓") && panel.text("speedAlarm").startsWith("✓"));
        }
        if (n == 42) {
            panel.render();
            CHECK(sawTransfer);
            panel.window.transferred = {};
            if (keepSpeedAlarm)
                break;
        }
    }
    CHECK(reference.size() == eventCount && panel.text("speed") == (keepSpeedAlarm ? "60,0" : "42,8"));
    if (!rollback) {
        CHECK(panel.saved.size() == reference.size());
        for (std::size_t i = 0; i < reference.size(); ++i)
            checkEvent(panel.saved[i], reference[i]);
    } else {
        readEmpty();
        CHECK(panel.text("storageWarning") == QStringLiteral("Не сохранено событий · %1").arg(eventCount));
    }
    inspectAll(panel, reference, false);
    panel.run.onAccepted({});
    panel.close();
    return reference;
}

void checkDisk(const QString &file, const std::vector<Event> &expectedRows, std::int64_t oldest = 1)
{
    HistoryStore store;
    CHECK(store.open(file).isEmpty());
    std::optional<std::int64_t> before;
    auto remaining = expectedRows.size();
    for (;;) {
        const auto page = store.read({1, 1, before});
        CHECK(page.error.empty());
        for (const auto &row : page.rows) {
            CHECK(remaining > 0);
            auto expectedRow = expectedRows[--remaining];
            expectedRow.utc = std::chrono::floor<milliseconds>(expectedRow.utc);
            CHECK(row.id == oldest + std::int64_t(remaining));
            checkEvent(row.event, expectedRow);
            before = row.id;
        }
        if (page.rows.size() < history_page_size)
            break;
    }
    CHECK(remaining == 0);
}

void cards(const QString &file, const QString &failed)
{
    auto events = record(file, false);
    checkDisk(file, events);
    // Same event number, session, frame, type and UTC. Only the run key
    // distinguishes the adjacent rows. A different speed exposes substitutions.
    auto other = events.back();
    other.run_id = {2};
    std::get<FrameFacts>(other.facts).speed_tenths_kmh = 109;
    {
        HistoryStore store;
        CHECK(store.open(file).isEmpty() && store.append(other).isEmpty());
    }
    events.push_back(other);
    {
        Panel panel(file, true);
        panel.click("screenButton");
        panel.render();
        CHECK(panel.text("latest").endsWith("—"));
        panel.read("historySource", {});
        panel.ready();
        inspectAll(panel, events, true);
        CHECK(!panel.trip.accepted_frames && panel.text("status") == "Ожидание данных");
        CHECK(panel.text("speed") == "—" && panel.queued.empty());
        panel.close();
    }
    checkDisk(file, events);
    record(failed, true);
    checkDisk(failed, {});
    std::puts("PASS selection memory=17 history=18 rolled_back=17");
}

// Real SELECT results are already queued on the GUI thread at this point.
// Leave the original event on the stack, run the scenario and let Qt deliver
// it normally afterwards. Only arm this filter on a quiet panel: startup is
// complete, there is one read and no writes or telemetry.
struct DelayRead final : QObject {
    std::function<void()> ready;

    bool eventFilter(QObject *receiver, QEvent *event) override
    {
        if (event->type() == QEvent::MetaCall && dynamic_cast<HistoryWorker *>(receiver) && ready) {
            auto act = std::exchange(ready, {});
            act();
        }
        return false;
    }
};

Event seed(int id)
{
    const bool open = id % 2 == 0;
    return {{1}, std::uint64_t(id), 1, UtcTime{} + milliseconds{id}, unsigned(id),
            id == 1 ? connected : open ? doors_on : doors_off, FrameFacts{420, 60, open}};
}

// A connection followed by one alternating door transition per datagram.
// This makes event, frame and input numbers equal, including rejected writes.
void advance(Panel &panel, QUdpSocket &sender, unsigned frame)
{
    auto bytes = QByteArray::fromHex("504701000000000001a4003cffe701e00c1c035200010000");
    bytes[3] = frame % 2 == 0 ? 1 : 0;
    qToBigEndian(quint32(frame), bytes.data() + 4);
    quint16 crc = 0xffff;
    for (int i = 0; i < 22; ++i) {
        crc ^= quint8(bytes[i]) << 8;
        for (int bit = 0; bit < 8; ++bit)
            crc = quint16((crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0));
    }
    qToBigEndian(crc, bytes.data() + 22);
    panel.now += 100ms;
    CHECK(sender.writeDatagram(bytes, QHostAddress::LocalHost, panel.run.port()) == bytes.size());
    until([&] { return panel.trip.accepted_frames == frame; });
    CHECK(panel.trip.frame_number == frame && panel.trip.connection == Connection::live);
    CHECK(panel.trip.doors_alarm == (frame % 2 ? Alarm::inactive : Alarm::active));
}

// T-19.3. A is the initial connection, so label 257 in T-16 is sequence 258.
// In the unavailable case there is no queue and we select the connection.
void currentEviction(const QString &file, bool unavailable)
{
    QSemaphore paused, resume;
    std::vector<Event> attempts;
    QueueObserver queue;
    queue.attempted = [&](const Event &event, std::size_t depth, bool accepted) {
        auto expectedRow = seed(int(attempts.size()) + 1);
        expectedRow.utc = event.utc;
        checkEvent(event, expectedRow);
        CHECK(accepted == (event.sequence != 258));
        if (event.sequence >= 2 && event.sequence <= 258)
            CHECK(depth == (accepted ? event.sequence - 1 : 256));
        attempts.push_back(event);
    };
    queue.replyPosted = [&](const Event &event) {
        if (event.sequence == 1) {
            paused.release();
            CHECK(resume.tryAcquire(1, 60000));
        }
    };
    Panel panel(file, false, {}, std::move(queue));
    panel.window.resize(1024, 720);
    until([&] { return panel.root->width() == 1024 && panel.root->height() == 720; });
    panel.click("screenButton");
    panel.render();
    CHECK(panel.item("historySource")->isEnabled() == !unavailable);
    QUdpSocket sender;
    sender.setProxy(QNetworkProxy{QNetworkProxy::NoProxy});
    const auto before = std::chrono::floor<milliseconds>(std::chrono::system_clock::now());
    advance(panel, sender, 1);
    const unsigned selected = unavailable ? 1 : 258;
    auto original = seed(selected);
    if (unavailable) {
        const auto rows = panel.window.scene().property("journalCards").toList();
        CHECK(rows.size() == 1 && panel.status.storage.unsaved == 1);
        const auto stamp = QDateTime::fromString(rows.front().toMap().value("utc").toString(),
                                                 Qt::ISODateWithMs);
        CHECK(stamp.isValid());
        original.utc = UtcTime{milliseconds{stamp.toMSecsSinceEpoch()}};
    } else {
        CHECK(paused.tryAcquire(1, 10000));
        until([&] { return panel.saved.size() == 1; });
        for (unsigned i = 2; i <= selected; ++i)
            advance(panel, sender, i);
        CHECK(attempts.size() == selected && panel.queued.size() == 257);
        CHECK(panel.status.storage.unsaved == 1);
        original = attempts.back();
    }
    CHECK(before <= original.utc && original.utc <= std::chrono::system_clock::now());
    panel.choose(0, original, false);
    const auto copy = cardFor(original);
    // An unchanged zero would not detect a reset of the reading position.
    auto *pane = panel.item("cardScroll");
    const auto pos = pane->mapToScene(pane->boundingRect().center()).toPoint();
    const auto range = pane->property("maxY").toReal();
    CHECK(range > 0 && pane->property("scrollY").toReal() == 0);
    QWheelEvent wheel(pos, panel.window.mapToGlobal(pos), {0, -24}, {0, -120},
                      Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
    QCoreApplication::sendEvent(&panel.window, &wheel);
    panel.render();
    const auto scroll = qMin(qreal(24), range);
    auto checkReading = [&] {
        const auto top = panel.item("cardBody")->mapToItem(pane, QPointF{}).y();
        CHECK(qAbs(pane->property("scrollY").toReal() - scroll) < 0.01);
        CHECK(qAbs(top + scroll) < 0.01);
    };
    checkReading();
    panel.window.transferred = [&](InputTime, const QImage &image) {
        CHECK(!image.isNull());
        const auto age = panel.trip.accepted_frames - selected;
        panel.verify(copy, age < 200 ? int(age) : -1, false);
        checkReading();
    };
    auto drain = [&](std::size_t expected) {
        while (panel.saved.size() < expected) {
            const auto n = panel.saved.size();
            until([&] { return panel.saved.size() > n; });
        }
        CHECK(panel.saved.size() == expected);
    };
    if (!unavailable) {
        CHECK(panel.saved.size() == 1 && panel.text("storageWarning") == "Не сохранено событий · 1");
        resume.release();
        drain(257);
        checkDisk(file, panel.queued);
    }
    for (unsigned i = 1; i <= 201; ++i) {
        advance(panel, sender, selected + i);
        CHECK(panel.status.storage.unsaved == (unavailable ? selected + i : 1));
        if (i >= 199) {
            panel.render();
            panel.verify(copy, i == 199 ? 199 : -1, false);
            const auto rows = panel.displayedRows();
            CHECK(rows.size() == 200);
            unsigned sequence = selected + i;
            for (const auto &entry : rows) {
                const auto key = QStringLiteral("01000000-0000-0000-0000-000000000000/")
                                 + QString::number(sequence--);
                CHECK(entry.toMap().value("key").toString() == key);
            }
        }
    }
    if (!unavailable)
        drain(458);
    panel.window.transferred = {};
    panel.click("closeCard");
    panel.render();
    CHECK(!panel.item("card")->isVisible() && panel.root->property("selectedIndex").toInt() == -1);
    const auto current = panel.window.scene().property("journalCards").toList();
    CHECK(current.size() == 200);
    const auto newest = current.front().toMap();
    auto replacement = seed(selected + 201);
    const auto stamp = QDateTime::fromString(newest.value("utc").toString(), Qt::ISODateWithMs);
    CHECK(stamp.isValid());
    replacement.utc = UtcTime{milliseconds{stamp.toMSecsSinceEpoch()}};
    panel.choose(0, replacement, false);
    panel.click("toggleJournal");
    panel.render();
    panel.click("toggleJournal");
    panel.render();
    CHECK(!panel.item("card")->isVisible() && panel.root->property("selectedIndex").toInt() == -1);
    panel.close();
    if (unavailable) {
        CHECK(attempts.empty() && panel.queued.empty() && panel.saved.empty());
    } else {
        CHECK(attempts.size() == 459 && panel.saved.size() == 458);
        attempts.erase(attempts.begin() + 257);
        checkDisk(file, attempts);
    }
    std::printf("PASS selection current=%u additions=199,200,201\n", selected);
}

// T-19.5. Seed the previous run, then add a real connection as row 10,000.
// First roll back after deletion, then commit the next transition.
void oldestCopy(const QString &file)
{
    {
        HistoryStore schema;
        CHECK(schema.open(file).isEmpty());
    }
    const auto name = QStringLiteral("selection_seed");
    {
        auto db = QSqlDatabase::addDatabase("QSQLITE", name);
        db.setDatabaseName(file);
        CHECK(db.open());
        QSqlQuery query(db);
        CHECK(query.exec(QStringLiteral(R"sql(
            WITH RECURSIVE n(x) AS (VALUES(1) UNION ALL SELECT x+1 FROM n WHERE x<9999)
            INSERT INTO events(run,sequence,session,utc_ms,frame,kind,speed,speed_limit,doors)
            SELECT X'02000000000000000000000000000000',CAST(x AS TEXT),1,x,x,
                   CASE WHEN x=1 THEN 0 WHEN x%2=0 THEN 3 ELSE 4 END,420,60,1-(x%2)
              FROM n ORDER BY x
        )sql")));
    }
    QSqlDatabase::removeDatabase(name);
    std::vector<Event> disk;
    for (int n = 1; n <= 9999; ++n) {
        auto event = seed(n);
        event.run_id = {2};
        disk.push_back(event);
    }
    const auto first = disk.front();
    const auto copy = cardFor(first);
    std::atomic<int> deletions{};
    Panel panel(file, false, [&](WriteStep step) {
        return step != WriteStep::evicted || ++deletions != 1;
    });
    QUdpSocket sender;
    sender.setProxy(QNetworkProxy{QNetworkProxy::NoProxy});
    advance(panel, sender, 1);
    until([&] { return panel.saved.size() == 1; });
    auto connection = seed(1);
    connection.utc = panel.saved.front().utc;
    checkEvent(panel.saved.front(), connection);
    disk.push_back(connection);
    checkDisk(file, disk);
    panel.click("screenButton");
    panel.render();
    auto walk = [&](bool initial, int newest) {
        panel.read(initial ? "historySource" : "historyRefresh", {});
        for (int pageNumber = 0; pageNumber < 200; ++pageNumber) {
            panel.ready();
            const auto rows = panel.history().value("rows").toList();
            CHECK(rows.size() == 50);
            int index = 9999 - pageNumber * 50;
            for (const auto &entry : rows)
                CHECK(entry.toMap().value("key").toString() == cardFor(disk[index--]).key);
            if (!initial) {
                const bool back = newest == 10000 && pageNumber == 199;
                panel.verify(copy, back ? 49 : -1, true, true);
            }
            if (pageNumber != 199)
                panel.read("historyNext", newest - pageNumber * 50 - 49);
        }
        const auto last = panel.history();
        panel.read("historyNext", newest - 9999);
        until([&] { return !panel.history().value("loading").toBool(); });
        panel.render();
        CHECK(panel.history().value("end").toBool() && panel.history().value("error").toString().isEmpty());
        CHECK(panel.history().value("page") == last.value("page"));
        CHECK(panel.history().value("rows") == last.value("rows"));
    };
    walk(true, 10000);
    panel.choose(49, first, true);
    panel.window.transferred = [&](InputTime, const QImage &image) {
        CHECK(!image.isNull());
        const auto rows = panel.history().value("rows").toList();
        CHECK(rows.size() == 50);
        const bool onPage = rows.back().toMap().value("key").toString() == copy.key;
        panel.verify(copy, onPage ? 49 : -1, true, true);
    };
    for (unsigned frame : {2u, 3u}) {
        const auto page = panel.history();
        const bool commit = frame == 3;
        advance(panel, sender, frame);
        until([&] { return panel.saved.size() + panel.status.storage.unsaved == frame; });
        CHECK(deletions == int(frame - 1) && panel.status.storage.unsaved == 1);
        CHECK(panel.saved.size() == frame - 1 && panel.queued.size() == frame);
        auto transition = seed(frame);
        transition.utc = panel.queued.back().utc;
        checkEvent(panel.queued.back(), transition);
        panel.render();
        CHECK(panel.text("storageWarning") == "Не сохранено событий · 1");
        CHECK(panel.history() == page);
        panel.verify(copy, 49, true);
        if (commit) {
            disk.erase(disk.begin());
            checkEvent(panel.saved.back(), transition);
            disk.push_back(transition);
        }
        checkDisk(file, disk, commit ? 2 : 1);
        walk(false, commit ? 10001 : 10000);
        if (!commit)
            panel.choose(49, first, true);
    }
    panel.window.transferred = {};
    panel.choose(49, disk.front(), true);
    panel.close();
    CHECK(panel.queued.size() == 3 && panel.saved.size() == 2);
    checkDisk(file, disk, 2);
    std::puts("PASS selection oldest=1 rollback=1 commit=1 rows=10000");
}

void page(Panel &panel, int first)
{
    panel.ready();
    const auto rows = panel.history().value("rows").toList();
    CHECK(rows.size() == 50 && panel.displayedRows() == rows);
    CHECK(panel.item("historyNext")->isEnabled());
    CHECK(panel.item("historyNext")->isVisible() && panel.text("historyStatus") == "На странице: 50");
    for (const auto &row : rows)
        CHECK(row.toMap().value("sequence").toInt() == first--);
}

void lock(QSqlDatabase &db, bool acquire)
{
    QSqlQuery query(db);
    CHECK(query.exec(acquire ? QStringLiteral("BEGIN EXCLUSIVE") : QStringLiteral("ROLLBACK")));
}

void retry(Panel &panel, HistoryStore &writer, QSqlDatabase &db)
{
    const auto chosen = cardFor(seed(71));
    panel.choose(49, seed(71), true);
    const auto original = panel.history().value("rows").toList();
    panel.window.transferred = [&](InputTime, const QImage &image) {
        CHECK(!image.isNull() && panel.displayedRows() == original);
        panel.verify(chosen, 49, true, true);
    };
    panel.read("historyRefresh", {});
    page(panel, 120);
    // Refresh starts at the top. Bring 71 back into view without selecting it again.
    panel.scrollTo(49, seed(71));
    panel.verify(chosen, 49, true);
    const auto beforeInsert = panel.history();
    CHECK(writer.append(seed(121)).isEmpty());
    panel.render();
    CHECK(panel.history() == beforeInsert);
    panel.verify(chosen, 49, true);
    panel.window.transferred = {};
    panel.read("historyRefresh", {});
    page(panel, 121);
    panel.verify(chosen, -1, true);

    auto fail = [&](const char *button, std::optional<std::int64_t> boundary, int index) {
        const auto previous = panel.history();
        lock(db, true);
        panel.read(button, boundary);
        until([&] { return !panel.history().value("loading").toBool(); });
        lock(db, false);
        panel.render();
        CHECK(!panel.history().value("error").toString().isEmpty());
        CHECK(panel.text("historyStatus").startsWith("Ошибка чтения истории"));
        CHECK(panel.history().value("page") == previous.value("page"));
        CHECK(panel.history().value("rows") == previous.value("rows"));
        CHECK(panel.status.storage.unsaved == 0);
        panel.verify(chosen, index, true);
        panel.read(button, boundary);
    };
    fail("historyNext", 72, -1);
    page(panel, 71);
    panel.verify(chosen, 0, true);
    fail("historyRefresh", {}, 0);
    page(panel, 121);
    panel.verify(chosen, -1, true);
}

enum class Action { refresh, source, journal };

void delayed(Panel &panel, HistoryStore &writer, QSqlDatabase &db, DelayRead &gate,
             int first, Action action, bool error, bool newerFirst)
{
    panel.choose(0, seed(first), true);
    const auto original = panel.reads.size();
    const bool next = action == Action::journal;
    if (error)
        lock(db, true);
    std::size_t marker = 0;
    QVariantMap before;
    gate.ready = [&] {
        CHECK(panel.reads.size() == original + 1 && panel.history().value("loading").toBool());
        const auto old = panel.reads.back();
        CHECK(next ? old.before == first - 49 : !old.before);
        if (error)
            lock(db, false);
        CHECK(writer.append(seed(first + 1)).isEmpty());
        if (action == Action::journal) {
            panel.click("toggleJournal");
            panel.render();
            CHECK(!panel.item("journal")->isVisible());
            panel.click("toggleJournal");
            panel.render();
        } else if (action == Action::source) {
            panel.click("historySource");
            panel.render();
        }
        if (action != Action::refresh) {
            CHECK(!panel.history().value("open").toBool());
            panel.emptyJournal(false);
        }

        // Prevent the newer read from finishing inside the mouse click when
        // checking the old-first order. Release immediately after dispatch.
        if (!newerFirst)
            lock(db, true);
        panel.read(action == Action::refresh ? "historyRefresh" : "historySource", {});
        if (!newerFirst)
            lock(db, false);
        const auto current = panel.reads.back();
        CHECK(current.number > old.number && current.generation > old.generation);
        if (newerFirst) {
            page(panel, first + 1);
            panel.choose(0, seed(first + 1), true);
        }
        CHECK(panel.history().value("loading").toBool() == !newerFirst);
        before = panel.history();
        marker = panel.publications.size();
    };
    panel.click(next ? "historyNext" : "historyRefresh");
    until([&] { return marker && panel.publications.size() > marker; });
    // A service reply publishes the current view even when the result was
    // rejected. Observe that publication, including the loading flag, before
    // inspecting the final state. A fast subsequent success cannot mask it.
    CHECK(panel.publications[marker] == before);
    page(panel, first + 1);
    if (!newerFirst) {
        if (action == Action::refresh)
            panel.verify(cardFor(seed(first)), 1, true);
        else
            CHECK(!panel.item("card")->isVisible() && panel.root->property("selectedIndex").toInt() == -1);
        panel.choose(0, seed(first + 1), true);
    }
    panel.verify(cardFor(seed(first + 1)), 0, true);
    panel.read("historyNext", first + 1 - 49);
    page(panel, first + 1 - 50);
    panel.verify(cardFor(seed(first + 1)), -1, true);
    panel.read("historyRefresh", {});
    page(panel, first + 1);
    CHECK(!panel.trip.accepted_frames && !panel.status.storage.unsaved && panel.queued.empty());
}

void delivery(const QString &file)
{
    HistoryStore writer;
    CHECK(writer.open(file).isEmpty());
    for (int id = 1; id <= 120; ++id)
        CHECK(writer.append(seed(id)).isEmpty());
    const auto name = QStringLiteral("selection_lock");
    {
        auto db = QSqlDatabase::addDatabase("QSQLITE", name);
        db.setDatabaseName(file);
        CHECK(db.open());
        Panel panel(file, true);
        panel.click("screenButton");
        panel.render();
        panel.read("historySource", {});
        page(panel, 120);
        retry(panel, writer, db);

        DelayRead gate;
        QCoreApplication::instance()->installEventFilter(&gate);
        int first = 121;
        for (auto action : {Action::refresh, Action::source, Action::journal})
            for (bool error : {false, true})
                for (bool newerFirst : {false, true})
                    delayed(panel, writer, db, gate, first++, action, error, newerFirst);
        QCoreApplication::instance()->removeEventFilter(&gate);
        panel.close();
        db.close();
    }
    QSqlDatabase::removeDatabase(name);
    std::puts("PASS selection delayed=12 retry=2");
}
} // namespace

int main(int argc, char **argv)
{
    QGuiApplication application(argc, argv);
#ifdef Q_OS_WIN
    if (QGuiApplication::platformName() == QStringLiteral("offscreen"))
        QGuiApplication::setFont(QFont(QStringLiteral("Arial")));
#endif
    application.setQuitOnLastWindowClosed(false);
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    QTemporaryDir directory;
    CHECK(directory.isValid());
    cards(directory.filePath("cards.sqlite"), directory.filePath("rollback.sqlite"));
    const auto atLimit = directory.filePath("limit.sqlite");
    checkDisk(atLimit, record(atLimit, false, true));
    std::puts("PASS selection T-09 speed=59.0,60.0 transitions=4,3");
    delivery(directory.filePath("delay.sqlite"));
    currentEviction(directory.filePath("missing/no.sqlite"), true);
    currentEviction(directory.filePath("queue.sqlite"), false);
    oldestCopy(directory.filePath("full.sqlite"));
}
