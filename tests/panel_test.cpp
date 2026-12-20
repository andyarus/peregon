#include "presentation.hpp"
#include "source_fixture.hpp"

#include <QEvent>
#include <QMouseEvent>
#include <QSGRendererInterface>
#include "input_loop.hpp"
#include "event_card.hpp"
#include "udp_source.hpp"

#include <QGuiApplication>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QQuickItem>
#include <QQuickView>
#include <QTest>
#include <QUdpSocket>

#include <array>
#include <chrono>
#include <functional>
#include <optional>

namespace {

using namespace std::chrono_literals;

peregon::TelemetryInput frame(std::uint32_t number, std::uint16_t speed,
                              std::uint16_t limit, std::int16_t effort,
                              std::uint16_t pressure, std::uint16_t voltage,
                              std::uint16_t distance, bool doors)
{
    return {.frame_number = number,
            .session = 1,
            .speed_tenths_kmh = speed,
            .speed_limit_kmh = limit,
            .effort_percent = effort,
            .pressure_kpa = pressure,
            .voltage_v = voltage,
            .distance_m = distance,
            .doors_open = doors};
}

QQuickItem *visualItem(QQuickItem *root, const QString &name)
{
    if (root->objectName() == name)
        return root;
    for (auto *child : root->childItems())
        if (auto *found = visualItem(child, name))
            return found;
    return nullptr;
}

bool checkText(QQuickView &view, const char *name, const QString &expected)
{
    const auto *item = visualItem(view.rootObject(), QString::fromUtf8(name));
    if (!item || !item->isVisible() || item->property("text").toString() != expected) {
        qCritical() << name << "expected visible text" << expected
                    << "actual" << (item ? item->property("text") : QVariant{});
        return false;
    }
    return true;
}

bool render(QQuickView &view, const QSize size, bool day, bool diagnostics)
{
    view.resize(size);
    view.rootObject()->setProperty("dayTheme", day);
    view.rootObject()->setProperty("diagnostics", diagnostics);
    QCoreApplication::processEvents();
    const auto image = view.grabWindow();
    if (view.size() != size || image.isNull()) {
        qCritical() << "render failed" << size << day << diagnostics
                    << view.size() << image.size();
        return false;
    }
    if (diagnostics && !checkText(view, "diagnosticsTitle",
                                  QStringLiteral("Текущий запуск · ревизия 0")))
        return false;
    if (diagnostics && !checkText(view, "diagnosticEvent0",
                                  QStringLiteral("#2 Двери открыты в движении")))
        return false;
    return true;
}

bool click(QQuickView &view, const char *name)
{
    auto *item = visualItem(view.rootObject(), QString::fromUtf8(name));
    if (!item || !item->isVisible())
        return false;
    const auto point = item->mapToScene({item->width() / 2, item->height() / 2}).toPoint();
    QTest::mouseClick(&view, Qt::LeftButton, Qt::NoModifier, point);
    QCoreApplication::processEvents();
    return true;
}

bool testPresentation()
{
    using namespace peregon;
    const auto zero = InputTime{};
    auto now = zero;
    TripModel model(65535, {});
    unsigned checks = 0;
    PanelSourceStatus source{true, 45454, {}};
    std::function<void()> recheck;
    Presentation window([&recheck] { recheck(); }, [&now] { return now; });
    recheck = [&] {
        ++checks;
        model.advance(now);
        window.publish(model, {}, source);
    };
    if (!window.start(model, source))
        return false;
    window.show();
    if (!QTest::qWaitForWindowExposed(&window))
        return false;
    auto &scene = window.scene();
    const auto transfer = [&] {
        QEvent event(QEvent::UpdateRequest);
        QCoreApplication::sendEvent(&window, &event);
    };
    const auto send = [&](std::uint32_t number, std::uint16_t speed) {
        auto input = frame(number, speed, 60, -100, 1000, 5000, 65535, true);
        input.session = 65535;
        if (model.ingest(input, now) != IngestResult::accepted)
            return false;
        window.publish(model, {}, source);
        return true;
    };

    if (!send(UINT32_MAX, 1600))
        return false;
    const auto original = window.transfers();
    transfer();
    if (window.transfers() != original + 1
        || !checkText(scene, "frame", QStringLiteral("4294967295"))
        || !checkText(scene, "session", QStringLiteral("Сеанс 65535")))
        return false;
    auto foreign = frame(0, 0, 60, 0, 480, 3000, 0, false);
    if (model.ingest(foreign, now) != IngestResult::session)
        return false;
    now += 100ms;
    if (!send(0, 0))
        return false;
    // The live scene has advanced, but the press still belongs to the image
    // transferred before frame zero arrived.
    auto *overview = visualItem(scene.rootObject(), QStringLiteral("overviewGesture"));
    if (!overview)
        return false;
    const auto spot = overview->mapToScene(QPointF(18, 18)).toPoint();
    const auto displayed = window.transfers();
    const auto mouse = [&](QEvent::Type kind, Qt::MouseButtons buttons) {
        QMouseEvent event(kind, spot, spot, window.mapToGlobal(spot),
                          Qt::LeftButton, buttons, Qt::NoModifier);
        QCoreApplication::sendEvent(&window, &event);
    };
    mouse(QEvent::MouseButtonPress, Qt::LeftButton);
    if (window.transfers() != displayed
        || overview->property("pressedKey").toString() !=
               eventCard(model.journal()[2]).value(QStringLiteral("key")).toString())
        return false;
    transfer();
    mouse(QEvent::MouseButtonRelease, Qt::NoButton);
    if (window.transfers() <= displayed || scene.rootObject()->property("diagnostics").toBool())
        return false;
    now = zero + 1599ms;
    model.advance(now);
    window.publish(model, {}, source);
    QTest::qWait(25); // Frozen input clock. Wall time must not expire this frame.
    auto before = window.transfers();
    transfer();
    if (window.transfers() != before + 1
        || !checkText(scene, "status", QStringLiteral("На связи"))
        || !checkText(scene, "speed", QStringLiteral("0,0"))
        || !checkText(scene, "doors", QStringLiteral("Открыты"))
        || !checkText(scene, "summaryEvent1",
                      QStringLiteral("#4\nТревога дверей снята\nкадр 0")))
        return false;
    // A repaint before the next input tick must not extend the frame's deadline.
    scene.rootObject()->setProperty("dayTheme", true);
    before = window.transfers();
    now = zero + 1600ms;
    transfer();
    now += 1ms;
    transfer();
    if (window.transfers() != before || checks != 0)
        return false;
    QCoreApplication::processEvents();
    transfer();
    if (checks != 1 || window.transfers() <= before
        || !checkText(scene, "status", QStringLiteral("Нет связи"))
        || !checkText(scene, "speed", QStringLiteral("—"))
        || !checkText(scene, "frame", QStringLiteral("0"))
        || model.journal().front().type != EventType::lost
        || model.journal().size() != 6)
        return false;
    if (!send(1, 420))
        return false;
    now += 1500ms;
    transfer();
    if (!send(2, 430))
        return false;
    const auto events = model.journal().size();
    QCoreApplication::processEvents();
    transfer();
    if (checks != 2 || model.journal().size() != events
        || !checkText(scene, "speed", QStringLiteral("43,0")))
        return false;

    auto *button = scene.rootObject()->findChild<QQuickItem *>(QStringLiteral("screenButton"));
    if (!button)
        return false;
    QTest::mouseClick(&window, Qt::LeftButton, Qt::NoModifier,
                      button->mapToScene(QPointF(10, 10)).toPoint());
    if (!scene.rootObject()->property("diagnostics").toBool()
        || !checkText(scene, "accepted", QStringLiteral("Принято кадров: 4")))
        return false;

    now += 1501ms;
    transfer();
    before = window.transfers();
    window.stop();
    QCoreApplication::processEvents();
    transfer();
    return checks == 2 && window.transfers() == before;
}

bool journalGestures(QQuickView &view)
{
    using namespace peregon;
    RunId run{7};
    TripModel trip(1, run);
    PanelSourceStatus source{true, 45454, {}};
    auto *root = view.rootObject();
    view.resize(1024, 768);
    root->setProperty("diagnostics", false);
    auto show = [&] {
        update_panel(view, trip.snapshot(), {}, source, trip.journal());
        QCoreApplication::processEvents();
        return !view.grabWindow().isNull();
    };
    auto item = [&](const char *name) { return visualItem(root, QString::fromUtf8(name)); };
    auto point = [&](const char *name, int y) {
        const auto *target = item(name);
        if (!target || !target->isVisible() || y >= target->height())
            return QPoint(-1, -1);
        return target->mapToScene(QPointF(20, y)).toPoint();
    };
    auto read = [&](const char *name) {
        const auto *target = item(name);
        return target ? target->property("text").toString() : QString{};
    };
    auto feed = [&](unsigned n) {
        const auto input = frame(n, 420 + n, 100, 25, 500, 3100, 800, n % 2 == 0);
        return trip.ingest(input, InputTime{} + n * 10ms) == IngestResult::accepted;
    };
    if (!feed(1) || !show() || !item("card") || item("card")->isVisible())
        return false;
    const auto key = eventCard(trip.journal().front()).value(QStringLiteral("key")).toString();

    // Overview changes between press and release. The new row must not open.
    const auto tile = point("overviewGesture", 15);
    QTest::mousePress(&view, Qt::LeftButton, Qt::NoModifier, tile);
    if (!feed(2) || !show())
        return false;
    QTest::mouseRelease(&view, Qt::LeftButton, Qt::NoModifier, tile);
    if (root->property("diagnostics").toBool() || item("card")->isVisible())
        return false;
    // The overview does not scroll. Movement within one tile still selects it.
    QTest::mousePress(&view, Qt::LeftButton, Qt::NoModifier, tile);
    QTest::mouseMove(&view, tile + QPoint(5, 8));
    QTest::mouseRelease(&view, Qt::LeftButton, Qt::NoModifier, tile + QPoint(5, 8));
    if (!show() || !root->property("diagnostics").toBool()
        || !checkText(view, "cardTitle", QStringLiteral("Двери открыты в движении"))
        || !read("cardBody").contains(QStringLiteral("Скорость 42,2 км/ч")))
        return false;
    const auto second = point("listGesture", 65);
    // Both rows fit. Moving vertically over the same row cannot scroll this list.
    QTest::mousePress(&view, Qt::LeftButton, Qt::NoModifier, second);
    QTest::mouseMove(&view, second + QPoint(0, 7));
    QTest::mouseRelease(&view, Qt::LeftButton, Qt::NoModifier, second + QPoint(0, 7));
    if (root->property("offset").toInt() != 0 || !checkText(view, "cardKey", key))
        return false;
    const auto body = read("cardBody");
    if (!body.contains(QStringLiteral("Скорость 42,1 км/ч"))
        || !body.contains(QStringLiteral("Сверьте номер сеанса")))
        return false;
    QTest::mousePress(&view, Qt::LeftButton, Qt::NoModifier, point("listGesture", 12));
    root->setProperty("diagnostics", false);
    root->setProperty("diagnostics", true);
    QTest::mouseRelease(&view, Qt::LeftButton, Qt::NoModifier, point("listGesture", 12));
    if (!checkText(view, "cardKey", key) || !click(view, "themeButton")
        || !click(view, "screenButton") || !click(view, "screenButton")
        || !checkText(view, "cardKey", key))
        return false;
    for (unsigned n = 3; n <= 200; ++n)
        if (!feed(n))
            return false;
    if (!show() || root->property("outside").toBool() || !checkText(view, "cardBody", body)
        || !checkText(view, "cardKey", key) || !checkText(view, "speed", QStringLiteral("62,0")))
        return false;
    for (unsigned n : {201u, 202u}) {
        if (!feed(n) || !show() || trip.journal().size() != 200
            || !checkText(view, "outside", QStringLiteral("Вне текущего журнала"))
            || !checkText(view, "cardKey", key) || !checkText(view, "cardBody", body)
            || root->property("selectedIndex").toInt() != -1)
            return false;
    }
    view.resize(1280, 720);
    if (!show())
        return false;
    auto *reading = item("cardScroll");
    if (!reading || reading->property("maxY").toReal() <= 0)
        return false;
    const auto bottom = reading->property("maxY").toReal();
    reading->setProperty("scrollY", bottom);
    view.resize(1920, 1080);
    if (!show() || reading->property("displayedY").toReal() != 0)
        return false;
    view.resize(1280, 720);
    if (!show() || reading->property("displayedY").toReal() != bottom
        || !checkText(view, "cardKey", key) || !checkText(view, "cardBody", body))
        return false;

    if (!click(view, "closeCard") || item("card")->isVisible() || !read("cardBody").isEmpty())
        return false;
    const auto first = point("listGesture", 15);
    QTest::mouseClick(&view, Qt::LeftButton, Qt::NoModifier, first);
    if (!item("card")->isVisible() || !click(view, "toggleJournal")
        || item("card")->isVisible() || !click(view, "toggleJournal"))
        return false;
    if (item("card")->isVisible() || !read("cardKey").isEmpty())
        return false;

    // With no selection the top follows new data. Do not select a replacement.
    const auto line = point("listGesture", 14);
    QTest::mousePress(&view, Qt::LeftButton, Qt::NoModifier, line);
    if (!feed(203) || !show())
        return false;
    QTest::mouseRelease(&view, Qt::LeftButton, Qt::NoModifier, line);
    if (item("card")->isVisible())
        return false;
    QTest::mouseClick(&view, Qt::LeftButton, Qt::NoModifier, line);
    if (!item("card")->isVisible())
        return false;
    const auto other = point("listGesture", 65);
    const auto otherKey = eventCard(trip.journal()[1]).value(QStringLiteral("key")).toString();
    QTest::mousePress(&view, Qt::LeftButton, Qt::NoModifier, other);
    root->setProperty("dayTheme", !root->property("dayTheme").toBool());
    if (!feed(204) || !show() || root->property("offset").toInt() != 52)
        return false;
    QTest::mouseRelease(&view, Qt::LeftButton, Qt::NoModifier, other);
    if (!checkText(view, "cardKey", otherKey) || !item("row1") || !item("row1")->property("selected").toBool())
        return false;

    // Horizontal movement cannot scroll the journal. The first visible row
    // is at model index one after the insertion above.
    const auto lineKey = eventCard(trip.journal()[1]).value(QStringLiteral("key")).toString();
    QTest::mousePress(&view, Qt::LeftButton, Qt::NoModifier, line);
    QTest::mouseMove(&view, line + QPoint(30, 0));
    QTest::mouseMove(&view, line);
    QTest::mouseRelease(&view, Qt::LeftButton, Qt::NoModifier, line);
    if (lineKey == otherKey || !checkText(view, "cardKey", lineKey))
        return false;
    // A real scroll cancels selection even if the pointer and row return.
    QTest::mousePress(&view, Qt::LeftButton, Qt::NoModifier, other);
    QTest::mouseMove(&view, other - QPoint(0, 9));
    if (root->property("offset").toInt() != 61)
        return false;
    QTest::mouseMove(&view, other);
    QTest::mouseRelease(&view, Qt::LeftButton, Qt::NoModifier, other);
    if (root->property("offset").toInt() != 52 || !checkText(view, "cardKey", lineKey))
        return false;
    QTest::mouseClick(&view, Qt::LeftButton, Qt::NoModifier, other);
    if (!checkText(view, "cardKey", otherKey))
        return false;
    // The journal moves down 18 px while the pointer stays over the first
    // visible row. A horizontal movement in window coordinates cannot scroll it.
    const auto held = point("listGesture", 32);
    QTest::mousePress(&view, Qt::LeftButton, Qt::NoModifier, held);
    view.resize(1280, 765);
    if (!show() || point("listGesture", 14) != held)
        return false;
    const auto moved = held + QPoint(1, 0);
    QTest::mouseMove(&view, moved);
    QTest::mouseRelease(&view, Qt::LeftButton, Qt::NoModifier, moved);
    if (root->property("offset").toInt() != 52 || !checkText(view, "cardKey", lineKey))
        return false;
    view.resize(1280, 720);
    if (!show() || point("listGesture", 14) != line)
        return false;
    QTest::mouseClick(&view, Qt::LeftButton, Qt::NoModifier, other);
    if (!checkText(view, "cardKey", otherKey))
        return false;
    root->setProperty("offset", 520.0);
    const auto drag = point("listGesture", 75);
    QTest::mousePress(&view, Qt::LeftButton, Qt::NoModifier, drag);
    QTest::mouseMove(&view, drag - QPoint(0, 10));
    if (root->property("offset").toInt() != 530 || !feed(205) || !show()
        || root->property("offset").toInt() != 582)
        return false;
    QTest::mouseMove(&view, drag - QPoint(0, 11));
    QTest::mouseRelease(&view, Qt::LeftButton, Qt::NoModifier, drag - QPoint(0, 11));
    return root->property("offset").toInt() == 583
        && checkText(view, "cardKey", otherKey) && click(view, "closeCard");
}

bool pendingEviction(bool flushBeforeRelease)
{
    using namespace peregon;
    auto now = InputTime{};
    TripModel trip(1, {});
    PanelSourceStatus source{true, 45454, {}};
    Presentation window([] {}, [&now] { return now; });
    if (!window.start(trip, source))
        return false;
    window.show();
    if (!QTest::qWaitForWindowExposed(&window))
        return false;
    auto *root = window.scene().rootObject();
    root->setProperty("diagnostics", true);
    const auto feed = [&](unsigned n) {
        now += 1ms;
        return trip.ingest(frame(n, 420, 60, 0, 500, 3100, 800, n % 2 == 0), now)
            == IngestResult::accepted;
    };
    for (unsigned n = 1; n <= 200; ++n)
        if (!feed(n))
            return false;
    const auto firstKey = eventCard(trip.journal().back()).value(QStringLiteral("key")).toString();
    window.publish(trip, {}, source);
    root->setProperty("offset", root->property("lastOffset"));
    const auto transfer = [&] {
        QEvent event(QEvent::UpdateRequest);
        QCoreApplication::sendEvent(&window, &event);
    };
    transfer();
    const auto count = window.transfers();
    auto *list = visualItem(root, QStringLiteral("listGesture"));
    if (!count || !list || list->height() < 52)
        return false;
    const auto spot = list->mapToScene(QPointF(10, list->height() - 20)).toPoint();
    const auto mouse = [&](QEvent::Type kind, Qt::MouseButtons buttons) {
        QMouseEvent event(kind, spot, spot, window.mapToGlobal(spot),
                          Qt::LeftButton, buttons, Qt::NoModifier);
        QCoreApplication::sendEvent(&window, &event);
    };
    mouse(QEvent::MouseButtonPress, Qt::LeftButton);
    if (list->property("pressedKey").toString() != firstKey || !feed(201) || !feed(202))
        return false;
    window.publish(trip, {}, source);
    if (flushBeforeRelease)
        transfer();
    if (window.transfers() != count + unsigned(flushBeforeRelease))
        return false;
    mouse(QEvent::MouseButtonRelease, Qt::NoButton);
    transfer();
    auto *card = visualItem(root, QStringLiteral("card"));
    if (!card || root->property("selectedIndex").toInt() != -1)
        return false;
    if (flushBeforeRelease)
        return !card->isVisible();
    return checkText(window.scene(), "cardKey", firstKey)
        && checkText(window.scene(), "outside", QStringLiteral("Вне текущего журнала"));
}


} // namespace

// A private, synchronous pause in the real transfer path. Normal window events
// never supply a callback. Only the test can also queue a late recheck.
struct PresentationTrial {
    enum class Hold { beforeDraw, afterPaint, supersede, close };

    static void run(bool diagnostics, Hold hold, std::chrono::milliseconds release)
    {
        using namespace peregon;
        using namespace std::chrono_literals;
        const auto start = InputTime{};
        auto now = start;
        TripModel model(1, RunId{1});
        PanelSourceStatus source{true, 45454, {}};
        unsigned checks = 0, publications = 0;
        std::uint64_t shown = 0;
        QImage last;
        bool zeroAllowed = false;
        std::function<void()> recheck;
        Presentation window([&] { recheck(); }, [&] { return now; });
        auto &view = window.scene();
        const auto publish = [&] {
            ++source.revision;
            window.publish(model, {}, source);
        };
        recheck = [&] {
            ++checks;
            const auto before = model.snapshot();
            model.advance(now);
            if (model.snapshot() != before)
                publish();
        };
        window.presentedState = [&](const TripSnapshot &state, const InputStats &,
                                    const PanelSourceStatus &published) {
            CHECK(published.revision == publications && state == model.snapshot());
            ++publications;
        };
        CHECK(window.start(model, source));
        window.show();
        CHECK(QTest::qWaitForWindowExposed(&window));
        // Use a separate, deliberately populated view. Compare just the status
        // and speed so a new revision, age, theme or card cannot mask stale digits.
        const auto dial = [](const QImage &image) {
            CHECK(!image.isNull());
            const auto scale = image.devicePixelRatio();
            return image.copy(0, qRound(90 * scale), qRound(370 * scale), qRound(136 * scale))
                .convertToFormat(QImage::Format_RGB32);
        };
        // Antialiasing can put the same glyph on opposite sides of a binary
        // threshold in two Qt scenes. Bound every RGB channel at every pixel.
        const auto matches = [](const QImage &image, const QImage &target) {
            if (image.isNull() || image.size() != target.size())
                return false;
            for (int y = 0; y < image.height(); ++y) {
                const auto *actual = reinterpret_cast<const QRgb *>(image.constScanLine(y));
                const auto *expected = reinterpret_cast<const QRgb *>(target.constScanLine(y));
                for (int x = 0; x < image.width(); ++x) {
                    if (qAbs(qRed(actual[x]) - qRed(expected[x])) > 24
                        || qAbs(qGreen(actual[x]) - qGreen(expected[x])) > 24
                        || qAbs(qBlue(actual[x]) - qBlue(expected[x])) > 24)
                        return false;
                }
            }
            return true;
        };
        QQuickView reference;
        TripSnapshot expected{.session = 1};
        CHECK(load_panel(reference, expected, {}, source));
        reference.resize(window.size());
        reference.create();
        reference.rootObject()->setSize(window.size());
        const auto sample = [&](std::optional<std::uint16_t> value, bool day, const QString &label) {
            expected.connection = value ? Connection::live : Connection::lost;
            expected.speed_tenths_kmh = value;
            update_panel(reference, expected, {}, source);
            CHECK(reference.rootObject()->setProperty("dayTheme", day));
            CHECK(checkText(reference, "speed", label));
            CHECK(checkText(reference, "status", value ? QStringLiteral("На связи")
                                                       : QStringLiteral("Нет связи")));
            return dial(reference.grabWindow());
        };
        const auto first = sample(420, false, QStringLiteral("42,0"));
        const auto zero = sample(0, false, QStringLiteral("0,0"));
        const bool day = release == 1599ms;
        const auto lost = sample(std::nullopt, day, QStringLiteral("—"));
        const auto restored = sample(430, day, QStringLiteral("43,0"));
        const auto freshZero = day ? sample(0, true, QStringLiteral("0,0")) : zero;
        CHECK(!matches(first, zero) && !matches(lost, freshZero));
        CHECK(!matches(restored, lost) && !matches(restored, freshZero));
        // A stale speed with an updated status must fail in either theme.
        const int cut = qRound(46 * lost.devicePixelRatio());
        const auto speedRegion = [cut](const QImage &part) {
            return part.copy(0, cut, part.width(), part.height() - cut);
        };
        CHECK(!matches(speedRegion(lost), speedRegion(freshZero)));
        CHECK(!matches(lost.copy(0, 0, lost.width(), cut),
                       freshZero.copy(0, 0, freshZero.width(), cut)));
        window.transferred = [&](InputTime at, const QImage &image) {
            CHECK(at == now && !image.isNull());
            const auto &state = model.snapshot();
            if (state.connection == Connection::lost) {
                CHECK(state.frame_number == 42 && matches(dial(image), lost));
            } else if (state.frame_number == 41) {
                CHECK(matches(dial(image), first));
            } else if (state.frame_number == 42) {
                CHECK(zeroAllowed && at == start + 1599ms && matches(dial(image), zero));
            } else {
                CHECK(state.frame_number == 43 && matches(dial(image), restored));
            }
            ++shown;
            last = image;
        };
        const auto draw = [&] {
            const auto before = shown;
            QEvent update(QEvent::UpdateRequest);
            QCoreApplication::sendEvent(&window, &update);
            CHECK(shown == before + 1);
        };
        const auto accept = [&](unsigned n, unsigned speed) {
            CHECK(model.ingest(frame(n, speed, 60, -25, 480, 3100, 850, false), now)
                  == IngestResult::accepted);
            CHECK(model.lastAccepted() == now);
        };
        accept(41, 420);
        publish();
        draw();
        if (diagnostics) {
            auto *area = visualItem(view.rootObject(), QStringLiteral("overviewGesture"));
            CHECK(area && area->isVisible());
            QTest::mouseClick(&window, Qt::LeftButton, Qt::NoModifier,
                              area->mapToScene(QPointF(15, 15)).toPoint());
            draw();
            CHECK(checkText(view, "cardTitle", QStringLiteral("Подключение")));
        }
        CHECK(view.rootObject()->property("diagnostics").toBool() == diagnostics);
        CHECK(checkText(view, "speed", QStringLiteral("42,0")));
        const auto previous = last;
        const auto before = shown;
        const bool replace = hold == Hold::supersede || hold == Hold::close;
        now = start + 100ms;
        accept(42, 0);
        if (!replace)
            now = start + 1599ms;
        model.advance(now);
        publish();
        const auto snapshot = model.snapshot();
        CHECK(snapshot.age == (replace ? 0ms : 1499ms) && snapshot.frame_number == 42);
        CHECK(snapshot.speed_tenths_kmh == 0 && model.lastAccepted() == start + 100ms);
        CHECK(publications == 3 && shown == before && model.journal().size() == 1);
        CHECK(checkText(view, "speed", QStringLiteral("0,0")));

        QImage prepared;
        QElapsedTimer elapsed;
        elapsed.start();
        if (hold == Hold::beforeDraw)
            now = start + release;
        CHECK(!window.pending_);
        zeroAllowed = !replace && release == 1599ms;
        window.transfer([&](const QImage &image) {
            CHECK(!image.isNull() && image != previous && prepared.isNull());
            CHECK(matches(dial(image), zero));
            CHECK(shown == before && checks == 0 && model.snapshot() == snapshot);
            prepared = image;
            if (replace) {
                // Return this attempt only after a later frame has really been flushed.
                window.requestRecheck();
                now = start + 200ms;
                accept(43, 430);
                publish();
                draw();
                CHECK(last != image && checkText(view, "speed", QStringLiteral("43,0")));
                if (hold == Hold::close)
                    CHECK(window.close());
            } else if (hold == Hold::afterPaint) {
                CHECK(now == start + 1599ms);
                now = start + release;
            }
        });
        CHECK(!prepared.isNull() && checks == 0);
        zeroAllowed = false;
        if (replace) {
            CHECK(shown == before + 1 && last != prepared && publications == 4);
            now = start + 1600ms;
            QCoreApplication::sendPostedEvents(&window, QEvent::MetaCall);
            CHECK(checks == unsigned(hold != Hold::close));
            CHECK(model.snapshot().frame_number == 43 && model.journal().size() == 1);
            if (hold != Hold::close) {
                draw();
                CHECK(checkText(view, "speed", QStringLiteral("43,0")));
                CHECK(model.snapshot().age == 1400ms && publications == 5);
            } else {
                CHECK(shown == before + 1 && publications == 4);
            }
            return;
        }

        if (release == 1599ms) {
            CHECK(shown == before + 1 && last == prepared && !window.pending_);
            CHECK(checkText(view, "status", QStringLiteral("На связи")));
            now = start + 1600ms;
            CHECK(view.rootObject()->setProperty("dayTheme", true));
            window.transfer();
        } else {
            CHECK(shown == before && last == previous);
        }
        const auto admitted = before + unsigned(release == 1599ms);
        CHECK(window.pending_);
        // A deadline crossed while rendering must schedule its own recovery.
        // Only the theme-change case gets a second attempt to test coalescing.
        if (release == 1599ms)
            window.transfer();
        CHECK(shown == admitted && checks == 0 && publications == 3);
        CHECK(model.snapshot() == snapshot && snapshot.connection == Connection::live);
        QCoreApplication::sendPostedEvents(&window, QEvent::MetaCall);
        CHECK(!window.pending_ && checks == 1 && publications == 4);
        CHECK(model.snapshot().connection == Connection::lost);
        CHECK(QTest::qWaitFor([&] { return shown > admitted; }, 2000));
        CHECK(elapsed.elapsed() < 2000 && checks == 1 && publications == 4);
        CHECK(last != previous && last != prepared && model.snapshot().connection == Connection::lost);
        CHECK(checkText(view, "status", QStringLiteral("Нет связи")));
        CHECK(checkText(view, "speed", QStringLiteral("—")));
        if (diagnostics)
            CHECK(checkText(view, "cardTitle", QStringLiteral("Подключение")));
        const auto &journal = model.journal();
        CHECK(journal.size() == 2 && journal.front().type == EventType::lost);
        CHECK(journal.front().frame_number == 42 && journal.back().type == EventType::connected);
        const auto &loss = std::get<LossFacts>(journal.front().facts);
        CHECK(loss.age == now - start - 100ms && loss.threshold == 1500ms);
        CHECK(model.snapshot().age == loss.age && !model.snapshot().speed_tenths_kmh);
        model.advance(now);
        window.requestRecheck();
        QCoreApplication::sendPostedEvents(&window, QEvent::MetaCall);
        CHECK(checks == 2 && publications == 4 && journal.size() == 2);
        now += 1ms;
        accept(43, 430);
        publish();
        draw();
        CHECK(checkText(view, "speed", QStringLiteral("43,0")));
        CHECK(journal.size() == 3 && journal.front().type == EventType::restored);
        CHECK(journal.front().frame_number == 43 && publications == 5);
    }

    static void check()
    {
        using namespace std::chrono_literals;
        for (bool diagnostics : {false, true}) {
            for (auto hold : {Hold::beforeDraw, Hold::afterPaint})
                for (auto release : {1599ms, 1600ms, 1601ms})
                    run(diagnostics, hold, release);
            run(diagnostics, Hold::supersede, 200ms);
            run(diagnostics, Hold::close, 200ms);
        }
    }
};

int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    app.setQuitOnLastWindowClosed(false);
    PresentationTrial::check();
    if (!testPresentation() || !pendingEviction(false) || !pendingEviction(true)) {
        qCritical("Presentation boundary test failed");
        return 1;
    }
    const auto start = peregon::InputTime{};
    peregon::RunId run{};
    peregon::TripModel model(1, run);
    PanelSourceStatus source{true, 45454, {}};
    QQuickView view;
    if (!load_panel(view, model.snapshot(), {}, source, model.journal()))
        return 1;

    view.resize(1280, 720);
    view.show();
    if (!QTest::qWaitForWindowExposed(&view) || view.grabWindow().isNull()) {
        qCritical("No rendered frame");
        return 1;
    }
    if (!checkText(view, "session", QStringLiteral("Сеанс 1"))
        || !checkText(view, "status", QStringLiteral("Ожидание данных"))
        || !checkText(view, "speed", QStringLiteral("—"))
        || !checkText(view, "sourceStatus", QStringLiteral("UDP 127.0.0.1:45454")))
        return 1;

    if (model.ingest(frame(41, 523, 60, 25, 480, 3100, 850, false), start)
        != peregon::IngestResult::accepted)
        return 1;
    update_panel(view, model.snapshot(), {}, source, model.journal());
    QCoreApplication::processEvents();
    if (view.grabWindow().isNull()
        || !checkText(view, "speed", QStringLiteral("52,3"))
        || !checkText(view, "limit", QStringLiteral("Лимит  60  км/ч"))
        || !checkText(view, "effort", QStringLiteral("Тяга 25 %"))
        || !checkText(view, "pressure", QStringLiteral("480  кПа"))
        || !checkText(view, "voltage", QStringLiteral("3100  В"))
        || !checkText(view, "distance", QStringLiteral("850  м"))
        || !checkText(view, "doors", QStringLiteral("Закрыты")))
        return 1;
    if (model.ingest(frame(42, 748, 80, -30, 515, 3201, 750, true), start + 100ms)
        != peregon::IngestResult::accepted)
        return 1;

    if (!click(view, "screenButton")
        || !view.rootObject()->property("diagnostics").toBool()
        || !click(view, "themeButton")
        || !view.rootObject()->property("dayTheme").toBool()
        || !click(view, "screenButton")
        || view.rootObject()->property("diagnostics").toBool())
        return 1;
    update_panel(view, model.snapshot(), {}, source, model.journal());
    QCoreApplication::processEvents();
    if (view.grabWindow().isNull()
        || !checkText(view, "status", QStringLiteral("На связи"))
        || !checkText(view, "speed", QStringLiteral("74,8"))
        || !checkText(view, "limit", QStringLiteral("Лимит  80  км/ч"))
        || !checkText(view, "effort", QStringLiteral("Торможение 30 %"))
        || !checkText(view, "pressure", QStringLiteral("515  кПа"))
        || !checkText(view, "voltage", QStringLiteral("3201  В"))
        || !checkText(view, "distance", QStringLiteral("750  м"))
        || !checkText(view, "doors", QStringLiteral("Открыты"))
        || !checkText(view, "frame", QStringLiteral("42"))
        || !checkText(view, "doorsAlarm", QStringLiteral("!  Двери открыты в движении"))
        || !checkText(view, "speedAlarm", QStringLiteral("✓  Превышение скорости")))
        return 1;

    for (const auto size : {QSize{1024, 768}, QSize{1280, 720}, QSize{1920, 1080}})
        for (const bool day : {false, true})
            for (const bool diagnostics : {false, true})
                if (!render(view, size, day, diagnostics))
                    return 1;

    if (model.ingest(frame(43, 523, 60, 25, 480, 3100, 850, false), start + 200ms)
        != peregon::IngestResult::accepted)
        return 1;
    update_panel(view, model.snapshot(), {}, source, model.journal());
    if (view.grabWindow().isNull()
        || !checkText(view, "speed", QStringLiteral("52,3"))
        || !checkText(view, "frame", QStringLiteral("43"))
        || !checkText(view, "limit", QStringLiteral("Лимит  60  км/ч"))
        || !checkText(view, "effort", QStringLiteral("Тяга 25 %"))
        || !checkText(view, "pressure", QStringLiteral("480  кПа"))
        || !checkText(view, "voltage", QStringLiteral("3100  В"))
        || !checkText(view, "distance", QStringLiteral("850  м"))
        || !checkText(view, "doors", QStringLiteral("Закрыты"))
        || !checkText(view, "doorsAlarm", QStringLiteral("✓  Двери открыты в движении")))
        return 1;

    if (model.ingest(frame(44, 748, 80, -30, 515, 3201, 750, true), start + 300ms)
        != peregon::IngestResult::accepted)
        return 1;
    update_panel(view, model.snapshot(), {}, source, model.journal());
    model.advance(start + 1800ms);
    update_panel(view, model.snapshot(), {}, source, model.journal());
    QCoreApplication::processEvents();
    if (!view.rootObject()->property("dayTheme").toBool()
        || !view.rootObject()->property("diagnostics").toBool()
        || !checkText(view, "frame", QStringLiteral("44"))
        || !checkText(view, "accepted", QStringLiteral("Принято кадров: 4"))
        || !checkText(view, "status", QStringLiteral("Нет связи"))
        || !checkText(view, "speed", QStringLiteral("—")))
        return 1;

    view.rootObject()->setProperty("diagnostics", false);
    QCoreApplication::processEvents();
    if (!checkText(view, "doorsAlarm",
                   QStringLiteral("!  Двери открыты в движении · Данные устарели")))
        return 1;

    peregon::InputStats fault{};
    fault.fault = true;
    fault.failures = 12;
    fault.discarded_pause = 10;
    fault.discarded_error = 11;
    auto rejected = model.snapshot();
    rejected.rejected = {.length = 1, .signature = 2, .version = 3, .flags = 4,
                         .crc = 5, .range = 6, .session = 7, .duplicate = 8,
                         .old_or_ambiguous = 9};
    const auto checkCounters = [&](bool zero) {
        QCoreApplication::processEvents();
        if (view.grabWindow().isNull())
            return false;
        const std::array<const char *, 12> names{
            "counterДлина", "counterСигнатура", "counterВерсия", "counterФлаги",
            "counterCRC", "counterДиапазон", "counterСеанс", "counterДубликаты",
            "counterСтарые", "counterПосле паузы", "counterПосле ошибки", "counterСбои входа"};
        for (std::size_t i = 0; i < names.size(); ++i) {
            if (!checkText(view, names[i], QString::number(zero ? 0 : int(i + 1))))
                return false;
        }
        return true;
    };
    update_panel(view, rejected, fault, source, model.journal());
    for (const bool diagnostics : {false, true}) {
        view.rootObject()->setProperty("diagnostics", diagnostics);
        if (!checkText(view, "sourceStatus",
                       QStringLiteral("UDP 127.0.0.1:45454  ·  ! Сбой операций входа")))
            return 1;
    }
    if (!checkCounters(false))
        return 1;
    update_panel(view, model.snapshot(), {}, source, model.journal());
    if (!checkCounters(true)
        || !checkText(view, "sourceStatus", QStringLiteral("UDP 127.0.0.1:45454")))
        return 1;
    source.open = false;
    source.error = QString(256, QChar(0x0428));
    update_panel(view, peregon::initial_snapshot(), {}, source);
    for (const auto size : {QSize{1024, 768}, QSize{1280, 720}, QSize{1920, 1080}}) {
        view.resize(size);
        QCoreApplication::processEvents();
        if (view.grabWindow().isNull()
            || !checkText(view, "serviceВход", QStringLiteral("Вход: Отключён"))
            || !checkText(view, "accepted", QStringLiteral("Принято кадров: 0")))
            return 1;
        const auto find = [&](const QString &name) {
            return view.rootObject()->findChild<QQuickItem *>(name);
        };
        const auto *error = find(QStringLiteral("sourceStatus"));
        const auto *title = find(QStringLiteral("diagnosticsTitle"));
        const auto *grid = find(QStringLiteral("counters"));
        if (!error || !title || !grid
            || !error->property("text").toString().contains(source.error)
            || error->mapRectToScene(error->boundingRect()).bottom()
                > title->mapRectToScene(title->boundingRect()).top()
            || grid->mapRectToScene(grid->boundingRect()).bottom() > view.height())
            return 1;
    }

    if (!journalGestures(view)) {
        qCritical("Journal gesture or card identity check failed");
        return 1;
    }
    peregon::TripModel udp_model(1, run);
    peregon::UdpSource udp(0);
    if (!udp.isOpen())
        return 1;
    PanelSourceStatus udp_status{true, udp.port(), {}, 0};
    peregon::InputLoop *loop_pointer = nullptr;
    peregon::InputLoop loop(udp, udp_model, std::chrono::steady_clock::now, [&] {
        ++udp_status.revision;
        update_panel(view, udp_model.snapshot(), loop_pointer->stats(), udp_status,
                     udp_model.journal());
    });
    loop_pointer = &loop;
    udp.onReady(loop, [&loop] { loop.notify(); });
    QUdpSocket sender;
    const auto initial = QByteArray::fromHex(
        "504701000000002901a4003c000f01620c1d03db000112ef");
    if (sender.writeDatagram(initial, QHostAddress::LocalHost, udp.port()) != initial.size())
        return 1;
    QElapsedTimer wait;
    wait.start();
    while (wait.elapsed() < 2000) {
        auto *speed_item = view.rootObject()->findChild<QQuickItem *>(QStringLiteral("speed"));
        if (speed_item && speed_item->property("text").toString() == QStringLiteral("42,0"))
            break;
        QTest::qWait(10);
    }
    if (!checkText(view, "speed", QStringLiteral("42,0"))
        || !checkText(view, "status", QStringLiteral("На связи")))
        return 1;
    loop.stop();
}
