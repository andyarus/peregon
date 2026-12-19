#pragma once

#include <QString>
#include <QVariantMap>

#include <cstdint>

struct StorageStatus {
    QString sqliteStatus{QStringLiteral("Отключено")};
    QString warning;
    std::uint64_t unsaved{};
    QVariantMap history;
    bool closing{};
    bool done{};
};
