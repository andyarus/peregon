// T-24: real UDP, QML, optional HTTP and export at fixed input times.
#include "panel_run.hpp"
#include "status_json.hpp"

#include <QDir>
#include <QFont>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QQuickItem>
#include <QQuickView>
#include <QTemporaryDir>
#include <QTest>
#include <QUdpSocket>
#include <QtEndian>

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

QByteArray packet(quint32 number) {
    // Session 1, 55.0 km/h, 60 km/h limit, 25% effort, 480 kPa, 3100 V, 100 m.
    auto wire = QByteArray::fromHex("50470100000000000226003c001901e00c1c006400010000");
    qToBigEndian(number, wire.data() + 4);
    quint16 crc = 0xffff;
    for (int i = 0; i < 22; ++i) {
        crc ^= quint8(wire[i]) << 8;
        for (int bit = 0; bit < 8; ++bit)
            crc = quint16((crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0));
    }
    qToBigEndian(crc, wire.data() + 22);
    return wire;
}

QJsonObject exported(quint16 port) {
    // The HTTP server has its own thread. No GUI publication or clock change
    // can intervene while Python checks both GETs and reads back the export.
    QProcess client;
    client.setProcessChannelMode(QProcess::ForwardedErrorChannel);
#ifdef Q_OS_WIN
    const auto python = qEnvironmentVariable("PEREGON_TEST_PYTHON", "python");
#else
    const auto python = qEnvironmentVariable("PEREGON_TEST_PYTHON", "python3");
#endif
    const auto script = qEnvironmentVariable("PEREGON_TEST_EXPORT", "tests/quality_export.py");
    client.start(python, {script, QString::number(port)});
    CHECK(client.waitForFinished(10000));
    CHECK(client.exitStatus() == QProcess::NormalExit && client.exitCode() == 0);
    const auto data = QJsonDocument::fromJson(client.readAllStandardOutput());
    CHECK(data.isObject());
    return data.object();
}

// Independent of the decoder, model and JSON encoders. All non-empty
// checkpoints follow the five CRC errors between frame UINT32_MAX and frame 0.
QJsonObject expectedStatus(qint64 revision, int count, quint32 frame, int age) {
    const bool lost = age >= 1500;
    const auto null = QJsonValue(QJsonValue::Null);
    QJsonValue readings = null;
    if (count && !lost)
        readings =
            QJsonObject{{"speed_tenths_kmh", 550}, {"speed_limit_kmh", 60}, {"effort_percent", 25},
                        {"pressure_kpa", 480},     {"voltage_v", 3100},     {"distance_m", 100},
                        {"doors_open", false}};
    const QJsonObject rejected{{"length", 0},  {"signature", 0},       {"version", 0},
                               {"flags", 0},   {"crc", count ? 5 : 0}, {"range", 0},
                               {"session", 0}, {"duplicate", 0},       {"old_or_ambiguous", 0}};
    return {{"revision", revision},
            {"session", 1},
            {"connection", !count ? "waiting"
                           : lost ? "lost"
                                  : "live"},
            {"frame", count ? QJsonValue(qint64(frame)) : null},
            {"age_ms", count ? QJsonValue(age) : null},
            {"accepted_frames", count},
            {"rejected", rejected},
            {"readings", readings},
            {"alarms", QJsonObject{{"doors", "inactive"}, {"speed", "inactive"}}},
            {"discarded_after_pause", 0},
            {"source_errors", 0},
            {"discarded_after_error", 0},
            {"input_fault", false},
            {"unsaved_events", 0},
            {"sqlite", "ready"}};
}

void testPanel(QSize size, bool day, const QString &directory, bool http) {
    scenario = QString("%1x%2-%3").arg(size.width()).arg(size.height()).arg(day ? "day" : "night");
    if (http)
        scenario += "-http";
    using namespace std::chrono_literals;
    QTemporaryDir work;
    CHECK(work.isValid());
    peregon::InputTime time{};
    peregon::TripSnapshot shown{};
    peregon::InputStats stats{};
    PanelSourceStatus source;
    int saved = 0;
    PanelRun run(
        1, {1}, work.filePath("events.sqlite"), 0, {}, [&] { return time; },
        http ? std::optional<quint16>(0) : std::nullopt);
    run.onWrite([&](const auto &, bool acknowledged) {
        if (acknowledged)
            ++saved;
    });
    auto &window = run.window();
    auto &view = window.scene();
    window.presentedState = [&](const auto &trip, const auto &input, const auto &status) {
        shown = trip;
        stats = input;
        source = status;
    };
    window.resize(size);
    run.start();
    CHECK(QTest::qWaitFor([&] { return window.transfers() > 0; }));
    CHECK(run.port() && source.open && source.storage.history.value("available").toBool());
    CHECK(bool(run.httpServer()) == http && bool(run.httpPort()) == http);
    CHECK(view.rootObject()->size() == QSizeF(size));

    QUdpSocket sender;
    const auto send = [&](quint32 number, std::chrono::milliseconds delay, bool corrupt = false) {
        time += delay;
        auto bytes = packet(number);
        if (corrupt)
            bytes[23] ^= 1;
        const auto accepted = shown.accepted_frames;
        const auto rejected = shown.rejected.crc;
        CHECK(sender.writeDatagram(bytes, QHostAddress::LocalHost, run.port()) == bytes.size());
        CHECK(QTest::qWaitFor([&] {
            return shown.accepted_frames == accepted + !corrupt &&
                   shown.rejected.crc == rejected + corrupt;
        }));
        if (!corrupt)
            CHECK(shown.frame_number == number && shown.age == 0ms && stats.last_accepted == time);
    };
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
        QTest::mouseClick(&window, Qt::LeftButton, Qt::NoModifier,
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
    qint64 previousRevision = -1;
    const auto render = [&](const QString &state, int count, quint32 frame, int age) {
        const auto before = window.transfers();
        window.requestUpdate();
        CHECK(QTest::qWaitFor([&] { return window.transfers() > before; }));
        auto image = view.grabWindow();
        CHECK(image.size() == size);
        CHECK(view.rootObject()->property("dayTheme").toBool() == day);
        CHECK(!source.storage.unsaved);
        const auto revision = qint64(source.revision);
        CHECK(revision > previousRevision);
        previousRevision = revision;
        auto full = expectedStatus(revision, count, frame, age);
        const auto connection = full.value("connection").toString();
        CHECK(text("status") == (connection == "waiting" ? "Ожидание данных"
                                 : connection == "lost"  ? "Нет связи"
                                                         : "На связи"));
        CHECK(text("session") == "Сеанс 1");
        const auto number = [](QJsonValue value) {
            return value.isNull() ? QStringLiteral("—") : QString::number(value.toInteger());
        };
        CHECK(text("frame") == number(full.value("frame")));
        CHECK(text("age") == QString("Возраст %1 мс").arg(number(full.value("age_ms"))));
        CHECK(text("accepted") ==
              QString("Принято кадров: %1").arg(number(full.value("accepted_frames"))));
        CHECK(text("counterCRC") == number(full.value("rejected").toObject().value("crc")));
        CHECK(text("qualityGaps") == number(expected.value("gaps")));
        CHECK(text("qualityIntervals") == number(expected.value("intervals")));
        CHECK(text("qualityMin") == number(expected.value("min_ms")));
        CHECK(text("qualityMax") == number(expected.value("max_ms")));
        CHECK(text("qualityLast") == number(expected.value("last_ms")));
        CHECK(text("qualityOutages") == number(expected.value("outages")));
        CHECK(text("qualityRecoveries") == number(expected.value("recoveries")));
        CHECK(text("qualityLostFrame") == number(expected.value("last_lost_frame")));
        CHECK(text("qualityRestoredFrame") == number(expected.value("last_restored_frame")));
        CHECK(text("qualityLastOutage") == number(expected.value("last_outage_ms")));
        CHECK(bool(find("qualitySaturated")) == expected.value("gaps_saturated").toBool());
        const auto recent = expected.value("recent_ms").toArray();
        CHECK(text("qualityWindow") == QString("%1 / 32").arg(recent.size()));
        CHECK(bool(find("qualityEmpty")) == recent.isEmpty());
        for (qsizetype i = 0; i < recent.size(); ++i)
            CHECK(item(QString("qualityBar%1").arg(i))->property("sample").toString() ==
                  number(recent[i]));
        CHECK(!find(QString("qualityBar%1").arg(recent.size())));
        CHECK(text("diagnosticsTitle") ==
              QString("Текущий запуск · ревизия %1").arg(source.revision));
        const auto status = statusJson(shown, stats, source);
        CHECK(QJsonDocument::fromJson(status).object() == full);
        full.insert("quality", expected);
        CHECK(QJsonDocument::fromJson(qualityJson(status, source.quality)).object() == full);
        if (http)
            CHECK(exported(run.httpPort()) == full);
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
    render("empty", 0, 0, 0);
    CHECK(text("serviceHTTP") == (http ? QString("HTTP: 127.0.0.1:%1").arg(run.httpPort())
                                       : QStringLiteral("HTTP: Отключено")));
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
        send(0, 200ms, true);
    // The input loop has serviced the queue throughout the outage.
    time += 500ms;
    CHECK(QTest::qWaitFor([&] { return shown.connection == peregon::Connection::lost; }));
    expected["outages"] = 1;
    expected["intervals"] = 1;
    expected["min_ms"] = 0;
    expected["max_ms"] = 0;
    expected["last_ms"] = 0;
    expected["last_lost_frame"] = qint64(UINT32_MAX);
    expected["recent_ms"] = QJsonArray{0};
    render("lost", 2, UINT32_MAX, 1500);
    CHECK(text("status") == "Нет связи" && text("age") == "Возраст 1500 мс");
    CHECK(text("counterCRC") == "5" && text("qualityLostFrame") == "4294967295");
    CHECK(text("qualityOutages") == "1" && text("qualityLastOutage") == "—");
    CHECK(text("qualityLast") == "0" && text("qualityMin") == "0");
    CHECK(item("qualityBar0")->property("sample").toString() == "0" && !find("qualityEmpty"));
    CHECK(!find("qualityBar1"));

    send(0, 0ms);
    expected["intervals"] = 2;
    expected["max_ms"] = 1500;
    expected["last_ms"] = 1500;
    expected["recoveries"] = 1;
    expected["last_restored_frame"] = 0;
    expected["last_outage_ms"] = 0;
    expected["recent_ms"] = QJsonArray{0, 1500};
    render("restored", 3, 0, 0);
    CHECK(text("status") == "На связи" && text("age") == "Возраст 0 мс");
    CHECK(text("qualityRestoredFrame") == "0" && text("qualityLastOutage") == "0");
    CHECK(text("qualityRecoveries") == "1" && text("qualityLast") == "1500");

    for (std::uint32_t number : {0x7fffffffu, 0xfffffffeu, 0x7ffffffdu})
        send(number, 100ms);
    for (int i = 1; i <= 32; ++i)
        send(0x7ffffffdu + i, std::chrono::milliseconds(i * 10));
    CHECK(QTest::qWaitFor([&] { return saved == 3; }));
    expected["intervals"] = 37;
    expected["gaps"] = qint64(6442450938);
    expected["last_ms"] = 320;
    QJsonArray samples;
    for (int i = 10; i <= 320; i += 10)
        samples.append(i);
    expected["recent_ms"] = samples;
    const auto image = render("full", 38, 0x8000001du, 0);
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
    if (!http) {
        // A separate display-only boundary needs billions of datagrams to reach via UDP.
        ++source.revision;
        source.quality.gaps = INT64_MAX;
        source.quality.gaps_saturated = true;
        expected["gaps"] = qint64(INT64_MAX);
        expected["gaps_saturated"] = true;
        update_panel(view, shown, stats, source);
        render("saturated", 38, 0x8000001du, 0);
        CHECK(text("qualityGaps") == "9223372036854775807");
        CHECK(!text("qualitySaturated").isEmpty());
    }
    click("toggleJournal");
    CHECK(find("journal") && !find("qualityPanel"));
    window.close();
    CHECK(QTest::qWaitFor([&] { return !window.isVisible(); }));
    CHECK(!http || run.httpServer()->isFinished());
    std::printf("PASS %s\n", qPrintable(scenario));
}
} // namespace

int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);
    app.setQuitOnLastWindowClosed(false);
#ifdef Q_OS_WIN
    if (QGuiApplication::platformName() == QStringLiteral("offscreen"))
        QGuiApplication::setFont(QFont(QStringLiteral("Arial")));
#endif
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    const auto directory = app.arguments().value(1);
    CHECK(directory.isEmpty() || QDir().mkpath(directory));
    for (auto size : {QSize(1024, 768), QSize(1280, 720), QSize(1920, 1080)})
        for (bool day : {false, true})
            for (bool http : {false, true})
                testPanel(size, day, directory, http);
}
