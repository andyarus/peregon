#include "display_samples.hpp"
#include "panel.hpp"
#include "event_card.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFont>
#include <QRawFont>
#include <QQuickItem>
#include <QQuickView>

#include <cstdlib>
#include <stdexcept>

namespace measure {

pg_frame expectedFrame(unsigned number, Mode mode)
{
    pg_frame frame{number, 720, 80, 0, 100, 2800, 2300, 1, false};
    if (mode == Mode::outage && number == 2)
        frame.speed_limit_kmh = 60;
    if (number <= 100)
        return frame;
    const int i = int(number) - 101;
    frame.distance_m = 2000 - 2 * i;
    frame.pressure_kpa = 200 + i;
    frame.effort_percent = i % 201 - 100;
    frame.voltage_v = 3000 + i;
    if (mode != Mode::baseline && i >= 200) {
        frame.speed_limit_kmh = 60;
        if (mode == Mode::dynamic) {
            frame.speed_tenths_kmh += (i - 200) % 101;
            frame.speed_limit_kmh -= (i - 200) % 31;
            frame.doors_open = i % 2;
        }
    }
    return frame;
}

namespace {

QByteArray signature(const QImage &image, QSize size)
{
    // Match the two fixed T-16 geometries at scale 1. The cutout spans
    // the age row on the left, ending in the gap before the first metric.
    if (image.size() != size || image.depth() != 32 || image.devicePixelRatio() != 1)
        return {};
    const bool compact = size == QSize(1024, 768);
    const int margin = compact ? 31 : 38;
    const int bottom = compact ? 397 : 378;
    QCryptographicHash hash(QCryptographicHash::Sha256);
    for (int y = 90; y < bottom + 56; ++y) {
        const int x = (y >= bottom - 44 && y < bottom) ? (compact ? 318 : 396) : margin;
        const auto *line = reinterpret_cast<const char *>(image.constScanLine(y));
        hash.addData(QByteArrayView(line + 4 * x, (size.width() - margin - x) * 4));
    }
    return hash.result();
}

void verifyLabel(QQuickView &view, const char *name, const QString &expected)
{
    auto *item = view.rootObject()->findChild<QQuickItem *>(QString::fromLatin1(name));
    if (!item || !item->isVisible() || item->property("text").toString() != expected
        || item->property("truncated").toBool()
        || item->property("contentWidth").toReal() > item->width() + 1
        || item->property("contentHeight").toReal() > item->height() + 1)
        throw std::runtime_error(std::string("Unexpected calibration label: ") + name);
}

using Regions = QHash<QString, QHash<QByteArray, QString>>;

void checkPixels(QQuickView &view, const QImage &image, Regions &regions, const QString &name)
{
    auto *item = view.rootObject()->findChild<QQuickItem *>(name);
    const auto rect = item->mapRectToScene(item->boundingRect()).toAlignedRect();
    if (rect.isEmpty() || !image.rect().contains(rect))
        throw std::runtime_error("Missing or clipped calibration region");
    const auto area = image.copy(rect).convertToFormat(QImage::Format_RGB32);
    const auto background = area.pixel(0, 0);
    int ink = 0;
    for (int y = 0; y < area.height(); ++y) {
        auto *line = reinterpret_cast<const QRgb *>(area.constScanLine(y));
        for (int x = 0; x < area.width(); ++x)
            ink += std::abs(qGray(line[x]) - qGray(background)) >= 48;
    }
    const auto value = item->property("text").toString();
    if (ink < 10)
        throw std::runtime_error("Unreadable calibration label");
    const auto key = QCryptographicHash::hash(QByteArrayView(
        reinterpret_cast<const char *>(area.constBits()), area.sizeInBytes()), QCryptographicHash::Sha256);
    auto &table = regions[name];
    if (table.contains(key) && table.value(key) != value)
        throw std::runtime_error(QStringLiteral("%1 has identical pixels for %2 and %3")
            .arg(name, table.value(key), value).toStdString());
    table.insert(key, value);
}

void checkReadings(QQuickView &view, const pg_frame &f)
{
    verifyLabel(view, "status", QStringLiteral("На связи"));
    verifyLabel(view, "speed", QStringLiteral("%1,%2").arg(f.speed_tenths_kmh / 10)
                                                       .arg(f.speed_tenths_kmh % 10));
    verifyLabel(view, "limit", QStringLiteral("Лимит  %1  км/ч").arg(f.speed_limit_kmh));
    verifyLabel(view, "pressure", QStringLiteral("%1  кПа").arg(f.pressure_kpa));
    verifyLabel(view, "voltage", QStringLiteral("%1  В").arg(f.voltage_v));
    verifyLabel(view, "distance", QStringLiteral("%1  м").arg(f.distance_m));
    verifyLabel(view, "frame", QString::number(f.frame_number));
    verifyLabel(view, "doors", f.doors_open ? QStringLiteral("Открыты") : QStringLiteral("Закрыты"));
    verifyLabel(view, "effort", f.effort_percent < 0
        ? QStringLiteral("Торможение %1 %").arg(-f.effort_percent)
        : f.effort_percent ? QStringLiteral("Тяга %1 %").arg(f.effort_percent) : QStringLiteral("Выбег"));
    verifyLabel(view, "doorsAlarm", (f.doors_open ? QStringLiteral("!  ") : QStringLiteral("✓  "))
                                    + QStringLiteral("Двери открыты в движении"));
    verifyLabel(view, "speedAlarm", (f.speed_limit_kmh == 80 ? QStringLiteral("✓  ") : QStringLiteral("!  "))
                                    + QStringLiteral("Превышение скорости"));
}

void checkLoss(QQuickView &view)
{
    verifyLabel(view, "status", QStringLiteral("Нет связи"));
    verifyLabel(view, "frame", QStringLiteral("4"));
    for (const auto name : {"speed", "doors", "effort"})
        verifyLabel(view, name, QStringLiteral("—"));
    verifyLabel(view, "limit", QStringLiteral("Лимит  —  км/ч"));
    verifyLabel(view, "pressure", QStringLiteral("—  кПа"));
    verifyLabel(view, "voltage", QStringLiteral("—  В"));
    verifyLabel(view, "distance", QStringLiteral("—  м"));
    verifyLabel(view, "speedAlarm", QStringLiteral("✓  Превышение скорости"));
    verifyLabel(view, "doorsAlarm", QStringLiteral("✓  Двери открыты в движении"));
}

} // namespace

DisplaySamples::DisplaySamples(Mode mode, QSize size, unsigned last) : size_(size)
{
    QQuickView reference;
    peregon::TripModel model(1, {1});
    const PanelSourceStatus source{true, 45454, {}};
    if (!load_panel(reference, model.snapshot(), {}, source))
        throw std::runtime_error("Cannot create reference scene");
    if (size != QSize(1280, 720) && size != QSize(1024, 768))
        throw std::runtime_error("Unsupported calibration geometry");
    reference.resize(size);
    reference.create();
    reference.rootObject()->setSize(size);
    const auto *status = reference.rootObject()->findChild<QQuickItem *>(QStringLiteral("status"));
    if (!status)
        throw std::runtime_error("No calibration status");
    const auto font = QRawFont::fromFont(status->property("font").value<QFont>());
    if (!font.isValid() || !font.supportsCharacter(0x0032u) || !font.supportsCharacter(0x0416u))
        throw std::runtime_error("Calibration requires digits and Cyrillic glyphs");
    Regions regions;
    for (unsigned n = 0; n <= last; ++n) {
        const auto at = Time{} + std::chrono::milliseconds(100 * n +
            (mode == Mode::outage && n > 4 ? 2900 : 0));
        if (n) {
            const auto f = expectedFrame(n, mode);
            const peregon::TelemetryInput row{n, 1, f.speed_tenths_kmh, f.speed_limit_kmh,
                f.effort_percent, f.pressure_kpa, f.voltage_v, f.distance_m, f.doors_open};
            if (model.ingest(row, at) != peregon::IngestResult::accepted)
                throw std::runtime_error("Invalid reference input");
            update_panel(reference, model.snapshot(), {}, source, {});
        }
        QCoreApplication::processEvents();
        const auto rendered = reference.grabWindow();
        if (n) {
            checkReadings(reference, expectedFrame(n, mode));
            for (const auto name : {"status", "speed", "limit", "pressure", "voltage", "distance",
                                    "frame", "doors", "effort", "speedAlarm", "doorsAlarm"})
                checkPixels(reference, rendered, regions, QString::fromLatin1(name));
        }
        const auto key = signature(rendered, size_);
        if (key.isEmpty() || index_.contains(key))
            throw std::runtime_error("Missing or indistinguishable reference image");
        index_.insert(key, int(n));
        if (mode == Mode::outage && n == 4) {
            model.advance(at + std::chrono::milliseconds(1500));
            update_panel(reference, model.snapshot(), {}, source, {});
            const auto lost = reference.grabWindow();
            checkLoss(reference);
            for (const auto name : {"status", "speed", "limit", "pressure", "voltage", "distance",
                                    "frame", "doors", "effort", "speedAlarm", "doorsAlarm"})
                checkPixels(reference, lost, regions, QString::fromLatin1(name));
            const auto lostKey = signature(lost, size_);
            if (lostKey.isEmpty() || index_.contains(lostKey))
                throw std::runtime_error("Missing or indistinguishable loss image");
            index_.insert(lostKey, lostImage);
        }
        if (n == 1 && mode == Mode::dynamic) {
            update_panel(reference, model.snapshot(), {}, source, model.journal());
            auto *root = reference.rootObject();
            const QVariant row = peregon::eventCard(model.journal().front());
            if (!QMetaObject::invokeMethod(root, "selectRow", Qt::DirectConnection,
                    Q_ARG(QVariant, row), Q_ARG(QVariant, QVariant(true))))
                throw std::runtime_error("Cannot open reference card");
            const auto image = reference.grabWindow();
            verifyLabel(reference, "cardTitle", QStringLiteral("Подключение"));
            verifyLabel(reference, "cardKey", row.toMap().value("key").toString());
            for (const auto name : {"cardTitle", "cardKey"}) {
                checkPixels(reference, image, regions, QString::fromLatin1(name));
                auto *item = root->findChild<QQuickItem *>(QString::fromLatin1(name));
                heading_ |= item->mapRectToScene(item->boundingRect()).toAlignedRect();
            }
            if (heading_.isEmpty() || !image.rect().contains(heading_))
                throw std::runtime_error("Clipped reference card");
            card_ = image.copy(heading_).convertToFormat(QImage::Format_RGB32);
        }
    }
}

bool DisplaySamples::cardMatches(const QImage &pixels) const
{
    return !card_.isNull() && pixels.copy(heading_).convertToFormat(QImage::Format_RGB32) == card_;
}

int DisplaySamples::recognize(const QImage &pixels) const
{
    return index_.value(signature(pixels, size_), -1);
}

} // namespace measure
