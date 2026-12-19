#include "panel.hpp"
#include "trip.hpp"

#include <QQuickView>
#include <QUrl>
#include <QVariantMap>

bool load_panel(QQuickView &view)
{
    const auto snapshot = peregon::initial_snapshot();
    view.setTitle(QStringLiteral("Перегон · Учебный стенд"));
    view.setMinimumSize({1024, 720});
    view.setResizeMode(QQuickView::SizeRootObjectToView);
    view.setInitialProperties({{QStringLiteral("session"), int(snapshot.session)}});
    view.setSource(QUrl(QStringLiteral("qrc:/qml/Main.qml")));
    return view.status() == QQuickView::Ready && view.rootObject() != nullptr;
}
