#include <QApplication>

#include "app/AppController.h"
#include "audio/WaveformScanner.h"
#include "ui/MainWindow.h"

// Widgets 自绘版入口（去掉 QML/Quick 场景图，目标低内存/CPU，接近 AIMP 路线）
int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("JT Player"));
    app.setOrganizationName(QStringLiteral("JT Player"));

    AppController controller;
    WaveformScanner waveform;
    controller.restoreState(); // 恢复播放列表与断点（不自动播放）

    MainWindow window(&controller, &waveform);
    window.show();

    const int rc = app.exec();
    controller.saveState();
    return rc;
}
