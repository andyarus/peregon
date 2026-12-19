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
#include <QSGRendererInterface>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTest>
#include <QTimeZone>
#include <QUdpSocket>
#include <QWheelEvent>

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

    Panel(const QString &file, bool fail = false, bool restart = false)
        : run(restart ? 2 : 1, RunId{std::uint8_t(restart ? 3 : 1)}, file, 0,
              [fail](WriteStep step) { return !fail || step != WriteStep::inserted; },
              [this] { return now; }), window(run.window())
    {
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

    void verify(const Card &card, int index, bool historical, bool scrolling = false) const
    {
        CHECK(text("cardKey") == card.key && text("cardTitle") == card.title);
        CHECK(text("cardOrigin") == (historical
            ? "История · На момент события · Копия при чтении" : "Текущий запуск · На момент события"));
        CHECK(text("cardBody") == card.body);
        CHECK(root->property("selectedIndex").toInt() == index);
        CHECK(item("outside")->isVisible() == (index < 0));
        if (index < 0)
            CHECK(text("outside") == "Вне страницы");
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

    void choose(int index, const Event &event, bool historical)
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
        QTest::mousePress(&window, Qt::LeftButton, Qt::NoModifier, target, 0);
        CHECK(list->property("pressedKey").toString() == expected.key);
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
            panel.click("themeButton");
            panel.render();
            panel.verify(cardFor(events.back()), 0, history);
        }
    }
    panel.window.transferred = {};
    panel.click("closeCard");
    panel.render();
    CHECK(!panel.item("card")->isVisible() && panel.root->property("selectedIndex").toInt() == -1);
    for (const char *name : {"cardKey", "cardTitle", "cardBody", "cardOrigin"})
        CHECK(panel.item(name)->property("text").toString().isEmpty());
    CHECK(panel.status.revision == revision && panel.trip.accepted_frames == total);
    CHECK(panel.reads.size() == reads && panel.queued.size() == queued);
}

std::vector<Event> record(const QString &file, bool rollback)
{
    Panel panel(file, rollback);
    panel.click("screenButton");
    panel.render();
    panel.read("historySource", {});
    panel.ready();
    CHECK(panel.history().value("rows").toList().isEmpty());
    panel.click("historySource");
    panel.render();

    QUdpSocket sender;
    sender.setProxy(QNetworkProxy{QNetworkProxy::NoProxy});
    auto send = [&](unsigned n) {
        const auto bytes = QByteArray::fromHex(frames[n - 40].wire);
        CHECK(sender.writeDatagram(bytes, QHostAddress::LocalHost, panel.run.port()) == bytes.size());
    };
    unsigned last = 39;
    std::uint64_t between{};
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
        while (reference.size() < std::size(expected) && expected[reference.size()].frame <= n) {
            const auto &step = expected[reference.size()];
            // A loss refers to the preceding frame but is raised with the next one.
            if (step.type == lost && step.frame == n)
                break;
            const auto i = reference.size();
            CHECK(i < panel.queued.size());
            const auto stamp = panel.queued[i].utc;
            CHECK(start <= stamp && stamp <= end);
            Event event{{1}, i + 1, 1, stamp, step.frame, step.type, frames[step.frame - 40].facts};
            if (step.type == lost)
                event.facts = LossFacts{step.age, 1500ms};
            checkEvent(panel.queued[i], event);
            reference.push_back(event);
        }
        CHECK(panel.queued.size() == reference.size());
        until([&] { return panel.saved.size() + panel.status.storage.unsaved == reference.size(); });
        CHECK(panel.status.storage.unsaved == (rollback ? reference.size() : 0));
        if (n == 40 || n == 42) {
            panel.render();
            CHECK(panel.text("frame") == QString::number(n) && panel.text("speed") == "59,0");
            CHECK(panel.text("doorsAlarm").startsWith("✓") && panel.text("speedAlarm").startsWith("✓"));
        }
    }
    CHECK(reference.size() == std::size(expected) && panel.text("speed") == "42,8");
    if (!rollback) {
        CHECK(panel.saved.size() == reference.size());
        for (std::size_t i = 0; i < reference.size(); ++i)
            checkEvent(panel.saved[i], reference[i]);
    }
    inspectAll(panel, reference, false);
    panel.run.onAccepted({});
    panel.close();
    return reference;
}

void checkDisk(const QString &file, const std::vector<Event> &expectedRows)
{
    HistoryStore store;
    CHECK(store.open(file).isEmpty());
    const auto page = store.read({1, 1, {}});
    CHECK(page.error.empty() && page.rows.size() == expectedRows.size());
    for (std::size_t i = 0; i < expectedRows.size(); ++i) {
        auto expectedRow = expectedRows[i];
        expectedRow.utc = std::chrono::floor<milliseconds>(expectedRow.utc);
        const auto &row = page.rows[expectedRows.size() - i - 1];
        CHECK(row.id == std::int64_t(i + 1));
        checkEvent(row.event, expectedRow);
    }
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
        Panel panel(file, false, true);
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

void page(Panel &panel, int first)
{
    panel.ready();
    const auto rows = panel.history().value("rows").toList();
    CHECK(rows.size() == 50 && panel.item("historyNext")->isEnabled());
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
    panel.choose(49, seed(71), true);
    CHECK(writer.append(seed(121)).isEmpty());
    panel.read("historyRefresh", {});
    page(panel, 121);
    const auto chosen = cardFor(seed(71));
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
        if (action != Action::refresh)
            CHECK(!panel.item("card")->isVisible() && !panel.history().value("open").toBool());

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
        Panel panel(file, false, true);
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
    delivery(directory.filePath("delay.sqlite"));
}
