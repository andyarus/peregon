#include "presentation.hpp"
#include "input_loop.hpp"
#include "udp_source.hpp"

#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QDebug>
#include <QGuiApplication>
#include <QSGRendererInterface>
#include <QUuid>

#include <algorithm>
#include <cstdint>
#include <memory>

namespace {

peregon::RunId newRunId()
{
    const auto bytes = QUuid::createUuid().toRfc4122();
    peregon::RunId id{};
    std::copy_n(reinterpret_cast<const std::uint8_t *>(bytes.constData()), id.size(), id.begin());
    return id;
}

} // namespace

int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);
    QCommandLineParser parser;
    parser.addHelpOption();
    parser.addOption(QCommandLineOption{QStringLiteral("session"), QStringLiteral("Номер сеанса (1–65535)"),
                      QStringLiteral("N"), QStringLiteral("1")});
    parser.process(app);
    bool valid = false;
    const auto session = parser.value(QStringLiteral("session")).toUShort(&valid);
    if (!valid || !session || !parser.positionalArguments().isEmpty()) {
        qCritical("Expected --session N, 1 <= N <= 65535");
        return 2;
    }

    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    peregon::TripModel model(session, newRunId());
    peregon::UdpSource source;
    PanelSourceStatus status{source.isOpen(), 45454, source.errorString(), 0};
    auto published = model.snapshot();
    peregon::InputStats stats;
    std::unique_ptr<peregon::InputLoop> loop;
    std::function<void()> publish;
    Presentation window([&] {
        if (loop) {
            model.advance(std::chrono::steady_clock::now());
            publish();
        }
    });
    if (!window.start(model, status))
        return 1;

    publish = [&] {
        if (model.snapshot() == published && loop->stats() == stats)
            return;
        published = model.snapshot();
        stats = loop->stats();
        ++status.revision;
        window.publish(model, stats, status);
    };
    if (source.isOpen()) {
        loop = std::make_unique<peregon::InputLoop>(
            source, model, std::chrono::steady_clock::now, publish);
        source.onReady(*loop, [&loop] { loop->notify(); });
    }
    QObject::connect(&app, &QCoreApplication::aboutToQuit, &window, [&] {
        window.stop();
        if (loop)
            loop->stop();
        source.close();
    });
    window.show();
    return app.exec();
}
