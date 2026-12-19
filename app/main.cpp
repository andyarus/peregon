#include "panel.hpp"

#include <QGuiApplication>
#include <QQuickView>

int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);
    QQuickView view;
    if (!load_panel(view)) {
        return 1;
    }
    view.show();
    return app.exec();
}
