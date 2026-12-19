#pragma once
// DESIGN.md 色板（Widgets 版，与旧 Theme.qml 同值）
#include <QColor>
#include <QFont>
#include <QString>

namespace theme {
inline const QColor bg() { return QColor(0x09, 0x0A, 0x0C); }
inline const QColor panel() { return QColor(0x12, 0x14, 0x1A); }
inline const QColor panel2() { return QColor(0x1A, 0x1D, 0x24); }
inline const QColor line() { return QColor(0x2A, 0x2E, 0x38); }
inline const QColor ink() { return QColor(0xEC, 0xEA, 0xE6); }
inline const QColor muted() { return QColor(0x8B, 0x90, 0x9A); }
inline const QColor accent() { return QColor(0xD4, 0x2B, 0x3A); }
inline const QColor signal() { return QColor(0x3D, 0xDB, 0xD9); }
inline const QColor gold() { return QColor(0xD4, 0xA8, 0x4B); }
inline const QColor ok() { return QColor(0x3E, 0xCF, 0x8E); }

inline QFont uiFont(int px, bool bold = false)
{
    QFont f(QStringLiteral("Microsoft YaHei UI"));
    f.setPixelSize(px);
    f.setBold(bold);
    return f;
}
inline QFont monoFont(int px, bool bold = false)
{
    QFont f(QStringLiteral("Consolas"));
    f.setPixelSize(px);
    f.setBold(bold);
    return f;
}
// 机架按钮样式（凹槽底、细边框、按下/悬停高亮）
inline QString buttonStyle()
{
    return QStringLiteral(
        "QPushButton{background:#1A1D24;color:#ECEAE6;border:1px solid #2A2E38;"
        "border-radius:3px;padding:4px 10px;}"
        "QPushButton:hover{border-color:#3DDBD9;color:#3DDBD9;}"
        "QPushButton:pressed{background:#12141A;}"
        "QPushButton:disabled{color:#555A64;border-color:#22252E;}");
}
inline QString fmtTime(double sec)
{
    if (sec < 0 || sec != sec)
        sec = 0;
    const int s = int(sec);
    return QStringLiteral("%1:%2").arg(s / 60, 2, 10, QLatin1Char('0'))
        .arg(s % 60, 2, 10, QLatin1Char('0'));
}
} // namespace theme
