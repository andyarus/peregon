// T-17: Qt Quick scene and rendered buffer only. Service states and history replies are fixtures.
#include "event_card.hpp"
#include "panel.hpp"
#include <QColor>
#include <QDeadlineTimer>
#include <QDir>
#include <QFile>
#include <QFont>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QQuickItem>
#include <QQuickView>
#include <QSGRendererInterface>
#include <QSignalSpy>
#include <QTest>
#include <QWheelEvent>

#include <cstdio>
#include <cstdlib>

namespace {
using namespace peregon;
using namespace std::chrono_literals;
QString scenario;
QString context;
#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "%s:%d %s [%s]\n", qPrintable(scenario), __LINE__, #expr, qPrintable(context)); \
    std::exit(EXIT_FAILURE); \
} } while (false)
QQuickItem *findItem(QQuickItem *item, const QString &name)
{
    if (item->objectName() == name) return item;
    for (auto *child : item->childItems())
        if (auto *found = findItem(child, name)) return found;
    return nullptr;
}

struct Layout {
    QStringList labels;
    QList<QRectF> boxes;
    QJsonArray regions;
    void inspect(QQuickItem *item, QRectF viewport, bool scrolling = false)
    {
        if (!item->isVisible()) return;
        const auto r = item->mapRectToScene({0, 0, item->width(), item->height()});
        const auto name = item->objectName();
        const auto text = item->property("text").toString();
        context = QString("%1 %2 %3x%4 at %5,%6").arg(name, text.left(40))
            .arg(r.width()).arg(r.height()).arg(r.x()).arg(r.y());
        const auto px = item->property("font").value<QFont>().pixelSize()
                      * item->mapRectToScene({0, 0, 1, 1}).height();
        regions.append(QJsonArray{name, r.x(), r.y(), r.width(), r.height(), px, text});
        if (!text.isEmpty()) {
            CHECK(px >= (name == "speed" ? 32 : 14) - 0.01 && item->opacity() > 0);
            CHECK(!item->property("truncated").toBool());
            CHECK(item->property("contentWidth").toReal() <= item->width() + 1);
            CHECK(item->property("contentHeight").toReal() <= item->height() + 1);
            CHECK(r.left() >= viewport.left() - 1 && r.right() <= viewport.right() + 1);
            CHECK(scrolling || viewport.adjusted(-1, -1, 1, 1).contains(r));
            // Exclude leading on adjacent lines. Keep the visible portion of scrolling text.
            auto ink = r.adjusted(0, px * .1, 0, -px * .1).intersected(viewport);
            if (!ink.isEmpty()) {
                for (const auto &other : boxes) CHECK(!ink.intersects(other));
                boxes.append(ink);
                labels.append(text);
            }
        }
        if (item->clip()) {
            CHECK(!r.isEmpty() && viewport.adjusted(-1, -1, 1, 1).contains(r));
            viewport = viewport.intersected(r);
        }
        for (auto *child : item->childItems())
            inspect(child, viewport, scrolling || item->clip());
    }
};

struct Panel : QQuickView {
    QQuickItem *visible(const QString &name)
    {
        context = name;
        auto *item = findItem(rootObject(), name);
        CHECK(item && item->isVisible() && item->width() > 0 && item->height() > 0);
        return item;
    }
    QString text(const QString &name) { return visible(name)->property("text").toString(); }
    bool flag(const char *name) { return rootObject()->property(name).toBool(); }
    void click(const QString &name)
    {
        auto *target = visible(name);
        CHECK(target->isEnabled());
        const auto p = target->mapToScene(target->boundingRect().center()).toPoint();
        CHECK(QRect(QPoint{}, size()).contains(p));
        QTest::mouseClick(this, Qt::LeftButton, Qt::NoModifier, p);
        QCoreApplication::processEvents();
    }
    void scroll(const QString &name)
    {
        auto *label = visible(name);
        auto *pane = label->parentItem()->parentItem();
        CHECK(pane->clip() && pane->height() >= 17);
        const auto p = pane->mapToScene(pane->boundingRect().center()).toPoint();
        for (int delta : {-4096, 4096}) {
            QWheelEvent wheel(p, mapToGlobal(p), {0, delta}, {0, delta < 0 ? -120 : 120},
                              Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
            QCoreApplication::sendEvent(this, &wheel);
            QCoreApplication::processEvents();
            const auto r = label->mapRectToItem(pane, label->boundingRect());
            CHECK(delta < 0 ? r.bottom() <= pane->height() + 1 : r.top() >= -1);
        }
    }
    void resizePanel(QSize target)
    {
        resize(target);
        // X11 can deliver the resize event later than QWindow::resize().
        // Wait for the actual scene before hit testing or recording geometry.
        QGuiApplication::sync();
        QDeadlineTimer limit(3000);
        while (size() != target || rootObject()->size() != QSizeF(target)) {
            CHECK(!limit.hasExpired());
            QTest::qWait(2);
        }
    }
    Layout render(QSize expected, const QString &directory = {})
    {
        QCoreApplication::processEvents();
        const auto image = grabWindow();
        CHECK(size() == expected && rootObject()->size() == QSizeF(expected));
        CHECK(image.size() == expected && devicePixelRatio() == 1);
        CHECK(image.pixelColor(0, 0) == QColor(flag("dayTheme") ? "#edf3f7" : "#0d1824"));
        Layout layout;
        layout.inspect(rootObject(), QRectF(QPointF{}, expected));
        if (!directory.isEmpty()) {
            const auto path = QDir(directory).filePath(scenario);
            CHECK(image.save(path + ".png"));
            QFile file(path + ".json");
            const auto bytes = QJsonDocument(layout.regions).toJson();
            CHECK(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.flush());
        }
        return layout;
    }
    void history(const TripModel &model, PanelSourceStatus source)
    {
        QSignalSpy spy(rootObject(), SIGNAL(historyAction(QString)));
        const auto action = [&](QString button, QString command) {
            click(button);
            CHECK(spy.size() == 1 && spy.takeFirst().first().toString() == command);
        };
        action("historySource", "open");
        TripModel previous(65535, {7}, [] { return UtcTime{}; });
        for (unsigned i = 0; i < 50; ++i)
            CHECK(previous.ingest({UINT32_MAX - 49 + i, 65535, 1600, 1, -100, 1000, 5000, 65535,
                                   i % 2 == 0}, InputTime{} + i * 1ms) == IngestResult::accepted);
        previous.advance(InputTime{} + 1549ms);
        QVariantList rows;
        for (const auto &event : previous.journal()) rows.append(eventCard(event));
        auto &state = source.storage.history;
        state = {{"open", true}, {"available", true}, {"page", "1"}, {"generation", "1"},
                 {"rows", rows.mid(0, 50)}, {"canNext", true}, {"end", false}};
        update_panel(*this, model.snapshot(), {}, source, model.journal());
        const auto original = size();
        render(original); click("row0"); render(original);
        const auto body = text("cardBody"), key = text("cardKey");
        CHECK(key == rows.first().toMap()["key"].toString() && text("cardTitle") == "Потеря связи");
        CHECK(body.contains("Возраст 1500 мс") && text("cardOrigin").contains("Копия при чтении"));
        scroll("cardBody");
        action("historyNext", "next");
        state.insert(QVariantMap{{"page", "2"}, {"rows", rows.mid(50)}, {"canNext", false}, {"end", true}});
        update_panel(*this, model.snapshot(), {}, source, model.journal());
        const auto other = width() == 1024 ? QSize(1920, 1080) : QSize(1024, 768);
        // A larger pane can reveal the whole text. In that case there is
        // no wheel action, but shrinking it must restore the reading point.
        qreal saved = 0;
        for (auto target : {other, original}) {
            auto *pane = visible("cardScroll");
            const auto top = [&] {
                return -visible("cardBody")->mapToItem(pane, QPointF{}).y();
            };
            const auto half = int(pane->property("maxY").toReal() / 2);
            if (half > 0 && !saved) {
                const auto pos = pane->mapToScene(pane->boundingRect().center()).toPoint();
                QWheelEvent wheel(pos, mapToGlobal(pos), {0, -half}, {0, -120},
                                  Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
                QCoreApplication::sendEvent(this, &wheel);
                saved = half;
            }
            const auto checkPosition = [&] {
                const auto maximum = pane->property("maxY").toReal();
                CHECK(qAbs(pane->property("scrollY").toReal() - saved) < 0.01);
                CHECK(qAbs(top() - qMin(saved, maximum)) < 0.01);
            };
            checkPosition();
            click("themeButton");
            checkPosition();
            resizePanel(target);
            render(target);
            checkPosition();
            CHECK(text("outside") == "Вне страницы" && text("cardKey") == key && text("cardBody") == body);
        }
        scroll("cardBody");
        action("historyRefresh", "refresh");
        auto *card = visible("card");
        click("closeCard");
        CHECK(!card->isVisible());
        action("historySource", "close");
        click("toggleJournal"); CHECK(!flag("journalOpen"));
        click("toggleJournal"); CHECK(flag("journalOpen") && !flag("historyOpen"));
    }
};
} // namespace

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
#ifdef Q_OS_WIN
    if (QGuiApplication::platformName() == QStringLiteral("offscreen"))
        QGuiApplication::setFont(QFont(QStringLiteral("Arial")));
#endif
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    const auto directory = app.arguments().value(1);
    CHECK(argc <= 2 && (directory.isEmpty() || QDir().mkpath(directory)));
    Panel view;
    CHECK(load_panel(view, initial_snapshot()));
    view.show();
    CHECK(QTest::qWaitForWindowExposed(&view));
    int count = 0;
    for (auto size : {QSize(1024, 768), QSize(1280, 720), QSize(1920, 1080)})
    for (bool day : {false, true}) for (bool diagnostics : {false, true})
    for (bool http : {false, true})
    for (QString status : {"Ожидание данных", "На связи", "Нет связи", "Ошибка приёма"}) {
        const bool live = status == "На связи", lost = status == "Нет связи", udp = status != "Ошибка приёма";
        scenario = QString("%1x%2-%3-%4-%5-%6").arg(size.width()).arg(size.height())
            .arg(day ? "day" : "night", diagnostics ? "diagnostics" : "motion", http ? "http" : "off", status);
        TripModel model(65535, {1}, [] { return UtcTime{}; });
        if (live || lost) {
            CHECK(model.ingest({UINT32_MAX, 65535, 1600, 1, -100, 1000, 5000, 65535, true}, {})
                  == IngestResult::accepted);
            model.advance(InputTime{} + (live ? 1499ms : 1500ms));
        }
        const QString error(256, QChar(0x0428));
        PanelSourceStatus source{udp, 45454, udp ? QString{} : error};
        source.storage.history = {{"available", true}, {"open", false}, {"canNext", false},
                                  {"end", false}, {"loading", false}, {"error", ""}};
        source.storage.sqliteStatus = "Готово";
        if (http) source.httpStatus = "127.0.0.1:45455";
        view.resizePanel(size);
        update_panel(view, model.snapshot(), {}, source, model.journal());
        if (view.flag("dayTheme") != day) view.click("themeButton");
        if (view.flag("diagnostics") != diagnostics) view.click("screenButton");
        const auto layout = view.render(size, directory);
        CHECK(view.flag("dayTheme") == day && view.flag("diagnostics") == diagnostics);
        CHECK(view.text("status") == status && view.text("session") == "Сеанс 65535");
        CHECK(layout.labels.contains("км/ч") && layout.labels.contains(
            live ? "Возраст 1499 мс" : lost ? "Возраст 1500 мс" : "Возраст — мс"));
        CHECK(view.text("speed") == (live ? "160,0" : "—") && view.text("doors") == (live ? "Открыты" : "—"));
        CHECK(view.text("limit") == (live ? "Лимит  1  км/ч" : "Лимит  —  км/ч"));
        CHECK(view.text("effort") == (live ? "Торможение 100 %" : "—"));
        CHECK(view.text("pressure") == (live ? "1000  кПа" : "—  кПа"));
        CHECK(view.text("voltage") == (live ? "5000  В" : "—  В"));
        CHECK(view.text("distance") == (live ? "65535  м" : "—  м"));
        CHECK(view.text("frame") == (live || lost ? "4294967295" : "—"));
        const auto alarmRect = [&](const char *key) {
            auto *label = view.visible(QString::fromLatin1(key));
            return label->mapRectToScene(label->boundingRect());
        };
        const auto doorsRect = alarmRect("doorsAlarm");
        const auto speedRect = alarmRect("speedAlarm");
        if (size.width() == 1024)
            CHECK(doorsRect.bottom() <= speedRect.top());
        else
            CHECK(doorsRect.right() <= speedRect.left());
        for (const auto name : {"doorsAlarm", "speedAlarm"}) {
            CHECK(view.text(name).startsWith(live || lost ? "!" : "✓"));
            CHECK(view.text(name).endsWith("Данные устарели") == lost);
        }
        if (!udp) {
            CHECK(view.text("sourceStatus").endsWith(error));
            view.scroll("sourceStatus");
        }
        if (!live && !lost)
            CHECK(layout.labels.contains(diagnostics ? "Текущий журнал пуст" : "Событий текущего запуска пока нет"));
        if (diagnostics) {
            CHECK(view.text("serviceHTTP") == "HTTP: " + source.httpStatus);
            view.history(model, source);
        } else if (live || lost) {
            view.click("summaryEvent0");
            CHECK(view.flag("diagnostics") && view.text("cardTitle") == (live ? "Превышение скорости" : "Потеря связи"));
            view.click("closeCard"); view.click("screenButton");
        }
        if (http) { source.httpFailed = true; source.httpStatus = "Ошибка · " + error; }
        source.storage.history["available"] = live || lost;
        source.storage.unsaved = live || lost;
        source.storage.warning = live || lost ? "Не сохранено событий · 1" : "История SQLite недоступна";
        source.storage.sqliteStatus = (live || lost ? "Ошибка записи · " : "Ошибка открытия · ") + error;
        const auto checkErrors = [&] {
            update_panel(view, model.snapshot(), {}, source, model.journal());
            for (bool away : {true, false}) {
                view.click("screenButton"); view.click("themeButton");
                CHECK(view.flag("diagnostics") == (diagnostics != away) && view.flag("dayTheme") == (day != away));
                view.render(size);
                CHECK(alarmRect("status").bottom() <= alarmRect("doorsAlarm").top());
                CHECK(alarmRect("speedAlarm").bottom() <= alarmRect("storageWarning").top());
                CHECK(view.text("storageWarning") == source.storage.warning + (http ? " · Ошибка HTTP" : ""));
                if (view.flag("diagnostics")) {
                    CHECK(view.text("serviceSQLite") == "SQLite: " + source.storage.sqliteStatus);
                    CHECK(view.text("serviceHTTP") == "HTTP: " + source.httpStatus);
                    view.scroll("serviceSQLite");
                    if (http) view.scroll("serviceHTTP");
                }
            }
        };
        checkErrors();
        if (lost && http) {
            source.storage.history["available"] = false;
            source.storage.warning = "История SQLite недоступна · Не сохранено событий · 1";
            source.storage.sqliteStatus = "Ошибка открытия · " + error;
            checkErrors();
        }
        ++count;
    }
    CHECK(count == 96);
}
