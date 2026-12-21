// T-24: exercise the real QML view with fixed readings and no HTTP service.
#include "panel.hpp"
#include "status_json.hpp"

#include <QDir>
#include <QFont>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQuickItem>
#include <QQuickView>
#include <QTest>

#include <cstdio>
#include <cstdlib>

namespace {
QString scenario;
#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            std::fprintf(stderr, "%s:%d %s\n", qPrintable(scenario), __LINE__, #expr);             \
            std::exit(EXIT_FAILURE);                                                               \
        }                                                                                          \
    } while (false)

QQuickItem *findVisible(QQuickItem *item, const QString &name) {
    if (!item->isVisible())
        return nullptr;
    if (item->objectName() == name)
        return item;
    for (auto *child : item->childItems())
        if (auto *found = findVisible(child, name))
            return found;
    return nullptr;
}

void inspect(QQuickItem *item, const QRectF &area, QList<QRectF> &boxes) {
    if (!item->isVisible())
        return;
    const auto rect = item->mapRectToScene(item->boundingRect());
    if (!item->property("text").toString().isEmpty()) {
        CHECK(item->property("font").value<QFont>().pixelSize() >= 14);
        CHECK(!item->property("truncated").toBool());
        CHECK(item->property("contentWidth").toReal() <= rect.width() + 1);
        CHECK(item->property("contentHeight").toReal() <= rect.height() + 1);
        CHECK(area.adjusted(-1, -1, 1, 1).contains(rect));
        for (const auto &other : boxes)
            CHECK(!other.intersects(rect));
        boxes.append(rect);
    }
    for (auto *child : item->childItems())
        inspect(child, area, boxes);
}

void testPanel(QSize size, bool day, const QString &directory) {
    scenario = QString("%1x%2-%3").arg(size.width()).arg(size.height()).arg(day ? "day" : "night");
    QQuickView view;
    PanelSourceStatus source;
    source.open = true;
    source.storage.history = {{"available", true}, {"open", false}};
    using namespace std::chrono_literals;
    peregon::TripModel model(1, {1}, [] { return peregon::UtcTime{}; });
    peregon::InputTime time{};
    const auto send = [&](std::uint32_t number, std::chrono::milliseconds delay) {
        time += delay;
        CHECK(model.ingest({number, 1, 550, 60, 25, 480, 3100, 100, false}, time) ==
              peregon::IngestResult::accepted);
    };
    CHECK(load_panel(view, model.snapshot(), {}, source));
    view.resize(size);
    view.show();
    CHECK(QTest::qWaitForWindowExposed(&view));
    QGuiApplication::sync();
    CHECK(view.rootObject()->size() == QSizeF(size));
    const auto find = [&](const QString &name) { return findVisible(view.rootObject(), name); };
    const auto item = [&](const QString &name) {
        auto *found = find(name);
        if (!found)
            std::fprintf(stderr, "Missing %s\n", qPrintable(name));
        CHECK(found && found->width() > 0 && found->height() > 0);
        return found;
    };
    const auto click = [&](const QString &name) {
        auto *target = item(name);
        CHECK(target->isEnabled());
        QTest::mouseClick(&view, Qt::LeftButton, Qt::NoModifier,
                          target->mapToScene(target->boundingRect().center()).toPoint());
        QCoreApplication::processEvents();
    };
    const auto text = [&](const QString &name) { return item(name)->property("text").toString(); };
    QJsonObject expected{{"gaps", 0},
                         {"gaps_saturated", false},
                         {"intervals", 0},
                         {"outages", 0},
                         {"recoveries", 0},
                         {"min_ms", QJsonValue::Null},
                         {"max_ms", QJsonValue::Null},
                         {"last_ms", QJsonValue::Null},
                         {"last_outage_ms", QJsonValue::Null},
                         {"last_lost_frame", QJsonValue::Null},
                         {"last_restored_frame", QJsonValue::Null},
                         {"recent_ms", QJsonArray{}}};
    const auto render = [&](const QString &state) {
        ++source.revision;
        update_panel(view, model.snapshot(), {}, source, model.journal());
        QCoreApplication::processEvents();
        auto image = view.grabWindow();
        CHECK(image.size() == size);
        CHECK(view.rootObject()->property("dayTheme").toBool() == day);
        const auto status = statusJson(model.snapshot(), {}, source);
        auto full = QJsonDocument::fromJson(qualityJson(status, source.quality)).object();
        CHECK(full.take("quality").toObject() == expected);
        CHECK(full == QJsonDocument::fromJson(status).object());
        CHECK(full.value("revision").toInteger() == qint64(source.revision));
        CHECK(text("diagnosticsTitle") ==
              QString("Текущий запуск · ревизия %1").arg(source.revision));
        auto *panel = item("qualityPanel");
        const auto area = panel->mapRectToScene(panel->boundingRect());
        CHECK(QRectF(QPointF{}, size).contains(area));
        CHECK(item("counters")->mapRectToScene(item("counters")->boundingRect()).right() <
              area.left());
        CHECK(!find("journal") && !find("card"));
        QList<QRectF> boxes;
        inspect(panel, area, boxes);
        if (!directory.isEmpty())
            CHECK(image.save(QDir(directory).filePath(scenario + "-" + state + ".png")));
        return image;
    };

    if (day)
        click("themeButton");
    click("screenButton");
    CHECK(find("journal") && !find("qualityPanel"));
    CHECK(item("toggleJournal")->property("label").toString().contains("Качество"));
    click("toggleJournal");
    render("empty");
    CHECK(text("serviceHTTP") == "HTTP: Отключено");
    CHECK(text("status") == "Ожидание данных");
    CHECK(find("qualityEmpty") && !find("qualityBar0") && !find("qualitySaturated"));
    for (auto name : {"qualityGaps", "qualityIntervals", "qualityOutages", "qualityRecoveries"})
        CHECK(text(name) == "0");
    for (auto name : {"qualityMin", "qualityMax", "qualityLast", "qualityLostFrame",
                      "qualityRestoredFrame", "qualityLastOutage"})
        CHECK(text(name) == "—");

    send(UINT32_MAX - 1, 0ms);
    send(UINT32_MAX, 0ms);
    for (int i = 0; i < 5; ++i)
        CHECK(model.reject(peregon::InputFailure::crc, time) == peregon::IngestResult::crc);
    model.advance(time + 1500ms);
    source.quality = model.quality();
    expected["outages"] = 1;
    expected["intervals"] = 1;
    expected["min_ms"] = 0;
    expected["max_ms"] = 0;
    expected["last_ms"] = 0;
    expected["last_lost_frame"] = qint64(UINT32_MAX);
    expected["recent_ms"] = QJsonArray{0};
    render("lost");
    CHECK(text("status") == "Нет связи" && text("age") == "Возраст 1500 мс");
    CHECK(text("counterCRC") == "5" && text("qualityLostFrame") == "4294967295");
    CHECK(text("qualityOutages") == "1" && text("qualityLastOutage") == "—");
    CHECK(text("qualityLast") == "0" && text("qualityMin") == "0");
    CHECK(item("qualityBar0")->property("sample").toString() == "0" && !find("qualityEmpty"));
    CHECK(!find("qualityBar1"));

    send(0, 1500ms);
    source.quality = model.quality();
    expected["intervals"] = 2;
    expected["max_ms"] = 1500;
    expected["last_ms"] = 1500;
    expected["recoveries"] = 1;
    expected["last_restored_frame"] = 0;
    expected["last_outage_ms"] = 0;
    expected["recent_ms"] = QJsonArray{0, 1500};
    render("restored");
    CHECK(text("status") == "На связи" && text("age") == "Возраст 0 мс");
    CHECK(text("qualityRestoredFrame") == "0" && text("qualityLastOutage") == "0");
    CHECK(text("qualityRecoveries") == "1" && text("qualityLast") == "1500");

    for (std::uint32_t number : {0x7fffffffu, 0xfffffffeu, 0x7ffffffdu})
        send(number, 100ms);
    for (int i = 1; i <= 32; ++i)
        send(0x7ffffffdu + i, std::chrono::milliseconds(i * 10));
    source.quality = model.quality();
    expected["intervals"] = 37;
    expected["gaps"] = qint64(6442450938);
    expected["last_ms"] = 320;
    QJsonArray samples;
    for (int i = 10; i <= 320; i += 10)
        samples.append(i);
    expected["recent_ms"] = samples;
    const auto image = render("full");
    CHECK(text("qualityGaps") == "6442450938" && !find("qualitySaturated"));
    CHECK(text("qualityIntervals") == "37" && text("qualityWindow") == "32 / 32");
    CHECK(text("qualityMin") == "0" && text("qualityMax") == "1500" &&
          text("qualityLast") == "320");
    QRectF previous;
    for (int i = 0; i < 32; ++i) {
        auto *bar = item(QString("qualityBar%1").arg(i));
        CHECK(bar->property("sample").toString() == QString::number((i + 1) * 10));
        const auto rect = bar->mapRectToScene(bar->boundingRect());
        CHECK(rect.left() > previous.right() && rect.height() > previous.height());
        const auto pixel = image.pixelColor(rect.center().toPoint());
        CHECK(pixel == bar->property("color").value<QColor>());
        previous = rect;
    }
    CHECK(!find("qualityBar32"));
    click("screenButton");
    CHECK(!find("qualityPanel"));
    click("screenButton");
    CHECK(text("qualityIntervals") == "37");
    source.quality.gaps = INT64_MAX;
    source.quality.gaps_saturated = true;
    expected["gaps"] = qint64(INT64_MAX);
    expected["gaps_saturated"] = true;
    render("saturated");
    CHECK(text("qualityGaps") == "9223372036854775807");
    CHECK(!text("qualitySaturated").isEmpty());
    click("toggleJournal");
    CHECK(find("journal") && !find("qualityPanel"));
}
} // namespace

int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);
#ifdef Q_OS_WIN
    if (QGuiApplication::platformName() == QStringLiteral("offscreen"))
        QGuiApplication::setFont(QFont(QStringLiteral("Arial")));
#endif
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    const auto directory = app.arguments().value(1);
    CHECK(directory.isEmpty() || QDir().mkpath(directory));
    for (auto size : {QSize(1024, 768), QSize(1280, 720), QSize(1920, 1080)})
        for (bool day : {false, true})
            testPanel(size, day, directory);
}
