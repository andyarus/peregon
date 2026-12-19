#include "panel.hpp"

#include <QGuiApplication>
#include <QQuickItem>
#include <QQuickView>
#include <QTest>

int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);
    QQuickView view;
    if (!load_panel(view)) {
        return 1;
    }

    view.show();
    if (!QTest::qWaitForWindowExposed(&view) || view.grabWindow().isNull()) {
        qCritical("No rendered frame");
        return 1;
    }

    const auto check = [&](const char *name, const QString &expected) {
        const auto *item = view.rootObject()->findChild<QQuickItem *>(QString::fromLatin1(name));
        if (!item || !item->isVisible() || item->property("text").toString() != expected) {
            qCritical() << name << "expected visible text" << expected;
            return false;
        }
        return true;
    };
    if (!check("session", QStringLiteral("Сеанс 1"))
        || !check("status", QStringLiteral("Ожидание данных"))
        || !check("speed", QStringLiteral("—"))) {
        return 1;
    }
}
