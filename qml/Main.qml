import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts

// 阶段0最小界面：深色底 + 打开文件 + 播放/暂停/停止 + 进度 + 音量。
// 色板取 DESIGN.md 原值，后续阶段2再做三栏机架风还原。
ApplicationWindow {
    id: window
    width: 720
    height: 420
    visible: true
    title: "JT Player"
    color: "#090A0C"

    readonly property color panel: "#12141A"
    readonly property color line: "#2A2E38"
    readonly property color ink: "#ECEAE6"
    readonly property color muted: "#8B909A"
    readonly property color accent: "#D42B3A"
    readonly property color signal: "#3DDBD9"
    readonly property color gold: "#D4A84B"

    function fmt(sec) {
        if (!isFinite(sec) || sec < 0) sec = 0
        var m = Math.floor(sec / 60)
        var s = Math.floor(sec % 60)
        return m + ":" + (s < 10 ? "0" : "") + s
    }

    FileDialog {
        id: fileDialog
        title: "打开音频文件"
        nameFilters: ["音频文件 (*.mp3 *.wav *.ogg *.flac *.m4a *.aac *.opus *.wma *.aiff)",
                      "所有文件 (*)"]
        onAccepted: player.openFile(selectedFile)
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 24
        spacing: 16

        Text {
            text: "JT PLAYER"
            color: window.gold
            font.pixelSize: 13
            font.letterSpacing: 3
            font.bold: true
        }

        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: 110
            color: window.panel
            border.color: window.line
            border.width: 1

            ColumnLayout {
                anchors.centerIn: parent
                spacing: 8
                Text {
                    Layout.alignment: Qt.AlignHCenter
                    text: player.fileName !== "" ? player.fileName : "未打开文件"
                    color: window.ink
                    font.pixelSize: 20
                    font.weight: Font.DemiBold
                    elide: Text.ElideMiddle
                }
                Text {
                    Layout.alignment: Qt.AlignHCenter
                    text: player.errorString !== "" ? player.errorString
                          : (player.playing ? "播放中" : "就绪")
                    color: player.errorString !== "" ? window.accent : window.muted
                    font.pixelSize: 12
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 10
            Text {
                text: window.fmt(player.position)
                color: window.signal
                font.family: "Consolas"
                font.pixelSize: 13
            }
            Slider {
                id: progress
                Layout.fillWidth: true
                from: 0
                to: Math.max(player.duration, 0.01)
                value: pressed ? value : player.position
                onMoved: player.seek(value)
            }
            Text {
                text: window.fmt(player.duration)
                color: window.muted
                font.family: "Consolas"
                font.pixelSize: 13
            }
        }

        RowLayout {
            Layout.alignment: Qt.AlignHCenter
            spacing: 12

            Button {
                text: "打开文件"
                onClicked: fileDialog.open()
            }
            Button {
                text: player.playing ? "暂停" : "播放"
                enabled: player.fileName !== ""
                onClicked: player.togglePlayPause()
            }
            Button {
                text: "停止"
                enabled: player.fileName !== ""
                onClicked: player.stop()
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 10
            Text {
                text: "音量"
                color: window.muted
                font.pixelSize: 12
            }
            Slider {
                Layout.fillWidth: true
                from: 0
                to: 1
                value: player.volume
                onMoved: player.volume = value
            }
            Text {
                text: Math.round(player.volume * 100) + "%"
                color: window.signal
                font.family: "Consolas"
                font.pixelSize: 13
            }
        }

        Item { Layout.fillHeight: true }
    }
}
