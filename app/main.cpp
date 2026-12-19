#include "panel_run.hpp"

#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QDebug>
#include <QDir>
#include <QGuiApplication>
#include <QStandardPaths>
#include <QSGRendererInterface>
#include <QUuid>

#include <algorithm>
#include <cstdint>
#include <string_view>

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
    // QGuiApplication reserves --session for desktop session management and
    // removes the following argument. Preserve the panel's public CLI.
    static char telemetrySession[] = "--telemetry-session";
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--session")
            argv[i] = telemetrySession;
    }
    QGuiApplication app(argc, argv);
    // Qt may remove its own switches. Restore only our placeholders, in
    // the surviving argv, including a literal file named "--session".
    static char original[] = "--session";
    for (int i = 1; i < argc; ++i) {
        if (argv[i] == telemetrySession)
            argv[i] = original;
    }
    QCommandLineParser parser;
    parser.addHelpOption();
    parser.addOption(QCommandLineOption{QStringLiteral("session"), QStringLiteral("Номер сеанса (1–65535)"),
                      QStringLiteral("N"), QStringLiteral("1")});
    parser.addOption(QCommandLineOption{QStringLiteral("database"), QStringLiteral("Файл истории SQLite"),
                                        QStringLiteral("FILE")});
    parser.addOption(QCommandLineOption{QStringLiteral("udp-port"), QStringLiteral("Порт приёма UDP"),
                                        QStringLiteral("PORT"), QStringLiteral("45454")});
    parser.addOption(QCommandLineOption{QStringLiteral("http-port"), QStringLiteral("Порт диагностики HTTP"),
                                        QStringLiteral("PORT"), QStringLiteral("45455")});
    parser.addOption(QCommandLineOption{QStringLiteral("no-http"), QStringLiteral("Отключить HTTP")});
    parser.process(app);
    bool valid = false;
    const auto session = parser.value(QStringLiteral("session")).toUShort(&valid);
    if (!valid || !session || !parser.positionalArguments().isEmpty()) {
        qCritical("Expected --session N, 1 <= N <= 65535");
        return 2;
    }

    bool udpOk = false, httpOk = false;
    const auto udp = parser.value(QStringLiteral("udp-port")).toUShort(&udpOk);
    const auto http = parser.value(QStringLiteral("http-port")).toUShort(&httpOk);
    const bool disabled = parser.isSet(QStringLiteral("no-http"));
    if (!udpOk || !udp || !httpOk || !http || (disabled && parser.isSet(QStringLiteral("http-port")))) {
        qCritical("Expected ports 1 to 65535. Use either --http-port or --no-http.");
        return 2;
    }

    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    auto file = parser.value(QStringLiteral("database"));
    if (!parser.isSet(QStringLiteral("database"))) {
        auto path = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
        if (!path.isEmpty() && QDir().mkpath(path))
            file = QDir(path).filePath(QStringLiteral("events.sqlite"));
    }
    PanelRun run(session, newRunId(), file, udp, {}, std::chrono::steady_clock::now,
                 disabled ? std::nullopt : std::optional<quint16>{http});
    run.start();
    return app.exec();
}
