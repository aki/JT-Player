#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlContext>

#include "app/AppController.h"
#include "audio/WaveformScanner.h"
#include "visual/VisualItems.h"

int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("JT Player"));
    app.setOrganizationName(QStringLiteral("JT Player"));

    AppController controller;
    WaveformScanner waveform;
    controller.restoreState(); // 恢复播放列表与断点（不自动播放）

    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
    engine.rootContext()->setContextProperty(QStringLiteral("player"), controller.player());
    engine.rootContext()->setContextProperty(QStringLiteral("playlist"), controller.playlist());
    engine.rootContext()->setContextProperty(QStringLiteral("waveform"), &waveform);
    engine.rootContext()->setContextProperty(QStringLiteral("lyrics"), controller.lyrics());
    qmlRegisterType<LevelMeterItem>("JTPlayer", 1, 0, "LevelMeter");
    qmlRegisterType<AnalogVuItem>("JTPlayer", 1, 0, "AnalogVu");
    qmlRegisterType<SpectrumItem>("JTPlayer", 1, 0, "Spectrum");
    qmlRegisterType<WaveformItem>("JTPlayer", 1, 0, "Waveform");
    qmlRegisterType<DiscBayItem>("JTPlayer", 1, 0, "DiscBay");
    // Theme.qml 单例（DESIGN.md 色板 token）
    qmlRegisterSingletonType(QUrl(QStringLiteral("qrc:/qml/Theme.qml")),
                             "JTPlayer", 1, 0, "Theme");
    engine.load(QUrl(QStringLiteral("qrc:/qml/Main.qml")));
    if (engine.rootObjects().isEmpty())
        return 1;

    const int rc = app.exec();
    controller.saveState();
    return rc;
}
