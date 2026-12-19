#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlContext>

#include "audio/PlayerEngine.h"

int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("JT Player"));
    app.setOrganizationName(QStringLiteral("JT Player"));

    PlayerEngine player;

    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty(QStringLiteral("player"), &player);
    engine.load(QUrl(QStringLiteral("qrc:/qml/Main.qml")));
    if (engine.rootObjects().isEmpty())
        return 1;
    return app.exec();
}
