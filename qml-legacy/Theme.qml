pragma Singleton
import QtQuick

// DESIGN.md 色板/字体 token（阶段1静态布局，阶段2仪表还原沿用）
QtObject {
    readonly property color bg: "#090A0C"
    readonly property color panel: "#12141A"
    readonly property color panel2: "#1A1D24"
    readonly property color line: "#2A2E38"
    readonly property color ink: "#ECEAE6"
    readonly property color muted: "#8B909A"
    readonly property color accent: "#D42B3A"
    readonly property color signal: "#3DDBD9"
    readonly property color gold: "#D4A84B"
    readonly property color ok: "#3ECF8E"

    readonly property string uiFont: "Microsoft YaHei UI"
    readonly property string monoFont: "Consolas"

    readonly property int sideWidth: 320 // 左右栏基准宽，Main.qml 按窗口宽在 300-340 间缩放
    readonly property int bottomHeight: 64
    readonly property int statusHeight: 30
}
