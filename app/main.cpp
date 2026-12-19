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
    parser.addOption(QCommandLineOption{QStringLiteral("database"), QStringLiteral("Файл истории SQLite"),
                                        QStringLiteral("FILE")});
    parser.process(app);
    bool valid = false;
    const auto session = parser.value(QStringLiteral("session")).toUShort(&valid);
    if (!valid || !session || !parser.positionalArguments().isEmpty()) {
        qCritical("Expected --session N, 1 <= N <= 65535");
        return 2;
    }

    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    auto file = parser.value(QStringLiteral("database"));
    if (!parser.isSet(QStringLiteral("database"))) {
        auto path = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
        if (!path.isEmpty() && QDir().mkpath(path))
            file = QDir(path).filePath(QStringLiteral("events.sqlite"));
    }
    PanelRun run(session, newRunId(), file);
    run.start();
    return app.exec();
}
