import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import JTPlayer 1.0

// 阶段1静态布局：状态条 + 三栏（左列表 / 中碟舱占位 / 右歌词占位）+ 底栏控制。
// VU/频谱/波形/碟舱旋转在阶段2做；色板字体走 Theme token。
ApplicationWindow {
    id: window
    width: 1280
    height: 800
    minimumWidth: 960
    minimumHeight: 600
    visible: true
    title: "JT Player"
    color: Theme.bg

    property var selectedRows: []
    property int anchorRow: -1

    function fmt(sec) {
        if (!isFinite(sec) || sec < 0) sec = 0
        var m = Math.floor(sec / 60)
        var s = Math.floor(sec % 60)
        return m + ":" + (s < 10 ? "0" : "") + s
    }
    function repeatLabel() {
        if (app.repeatMode === 1) return "单曲循环"
        if (app.repeatMode === 2) return "随机播放"
        return "列表循环"
    }
    function isSelected(row) { return selectedRows.indexOf(row) >= 0 }
    function selectRow(row, modifiers) {
        if (modifiers & Qt.ControlModifier) {
            var arr = selectedRows.slice()
            var i = arr.indexOf(row)
            if (i >= 0) arr.splice(i, 1); else arr.push(row)
            selectedRows = arr
            anchorRow = row
        } else if ((modifiers & Qt.ShiftModifier) && anchorRow >= 0) {
            var a = Math.min(anchorRow, row), b = Math.max(anchorRow, row)
            var range = []
            for (var r = a; r <= b; ++r) range.push(r)
            selectedRows = range
        } else {
            selectedRows = [row]
            anchorRow = row
        }
    }
    function deleteSelected() {
        if (selectedRows.length === 0) return
        playlist.removeRowsAt(selectedRows)
        selectedRows = []
        anchorRow = -1
    }

    FileDialog {
        id: fileDialog
        title: "添加音频文件"
        fileMode: FileDialog.OpenFiles
        nameFilters: ["音频文件 (*.mp3 *.wav *.ogg *.oga *.flac *.aiff *.aif *.m4a *.aac *.opus *.wma)",
                      "所有文件 (*)"]
        onAccepted: playlist.addFiles(selectedFiles)
    }
    FolderDialog {
        id: folderDialog
        title: "添加文件夹（递归扫描）"
        onAccepted: playlist.addFolder(selectedFolder)
    }

    DropArea {
        anchors.fill: parent
        onDropped: function(drop) {
            if (drop.hasUrls) app.addFilesAndPlay(drop.urls)
        }
    }

    Shortcut { sequence: "Space"; onActivated: app.togglePlayPause() }
    Shortcut { sequence: "Delete"; onActivated: window.deleteSelected() }
    Shortcut { sequence: "Left"; onActivated: player.seek(player.position - 5) }
    Shortcut { sequence: "Right"; onActivated: player.seek(player.position + 5) }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        // ---- 顶部状态条 ----
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: Theme.statusHeight
            color: Theme.panel
            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 12
                anchors.rightMargin: 12
                Text {
                    text: "JT PLAYER"
                    color: Theme.gold
                    font.family: Theme.uiFont
                    font.pixelSize: 11
                    font.letterSpacing: 3
                    font.bold: true
                }
                Text {
                    text: player.errorString !== "" ? player.errorString
                          : (player.playing ? "播放中" : "就绪")
                    color: player.errorString !== "" ? Theme.accent : Theme.muted
                    font.family: Theme.uiFont
                    font.pixelSize: 11
                    elide: Text.ElideRight
                    Layout.fillWidth: true
                }
                Text {
                    text: playlist.totalCount + " 首"
                    color: Theme.muted
                    font.family: Theme.monoFont
                    font.pixelSize: 11
                }
            }
            Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: Theme.line }
        }

        // ---- 三栏 ----
        RowLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: 0

            // 左：播放列表
            Rectangle {
                Layout.preferredWidth: Theme.sideWidth
                Layout.fillHeight: true
                color: Theme.panel
                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: 12
                    spacing: 8

                    Text {
                        text: "播放列表 PLAYLIST"
                        color: Theme.muted
                        font.family: Theme.uiFont
                        font.pixelSize: 10
                        font.letterSpacing: 2
                    }
                    TextField {
                        id: searchField
                        Layout.fillWidth: true
                        placeholderText: "搜索…"
                        color: Theme.ink
                        font.family: Theme.uiFont
                        font.pixelSize: 12
                        background: Rectangle {
                            color: Theme.panel2
                            border.color: Theme.line
                            border.width: 1
                        }
                        onTextChanged: playlist.filter = text
                    }

                    ListView {
                        id: listView
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        clip: true
                        model: playlist
                        currentIndex: playlist.currentRow
                        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

                        delegate: Rectangle {
                            id: rowItem
                            required property int index
                            required property string title
                            required property bool isCurrent
                            width: listView.width
                            height: 36
                            color: window.isSelected(index) ? Theme.panel2
                                   : (isCurrent ? "#1E2129" : "transparent")
                            Rectangle {
                                visible: rowItem.isCurrent
                                width: 3; height: parent.height
                                color: Theme.accent
                            }
                            RowLayout {
                                anchors.fill: parent
                                anchors.leftMargin: 10
                                anchors.rightMargin: 8
                                spacing: 8
                                Text {
                                    text: (rowItem.index + 1)
                                    color: Theme.muted
                                    font.family: Theme.monoFont
                                    font.pixelSize: 11
                                    Layout.preferredWidth: 28
                                }
                                Text {
                                    text: rowItem.title
                                    color: rowItem.isCurrent ? Theme.signal : Theme.ink
                                    font.family: Theme.uiFont
                                    font.pixelSize: 13
                                    elide: Text.ElideRight
                                    Layout.fillWidth: true
                                }
                                Text {
                                    text: "≡"
                                    color: Theme.muted
                                    font.pixelSize: 14
                                    MouseArea {
                                        anchors.fill: parent
                                        anchors.margins: -6
                                        cursorShape: Qt.SizeVerCursor
                                        property real startY: 0
                                        onPressed: function(mouse) { startY = mouse.y }
                                        onReleased: function(mouse) {
                                            var delta = Math.round((mouse.y - startY) / 36)
                                            if (delta !== 0)
                                                playlist.moveRow(rowItem.index,
                                                                 rowItem.index + delta)
                                        }
                                    }
                                }
                            }
                            MouseArea {
                                anchors.fill: parent
                                anchors.rightMargin: 28
                                onClicked: function(mouse) {
                                    window.selectRow(rowItem.index, mouse.modifiers)
                                }
                                onDoubleClicked: app.playAtRow(rowItem.index)
                            }
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 6
                        Button { text: "添加文件"; onClicked: fileDialog.open() }
                        Button { text: "添加文件夹"; onClicked: folderDialog.open() }
                        Button {
                            text: "删除选中"
                            enabled: window.selectedRows.length > 0
                            onClicked: window.deleteSelected()
                        }
                        Button { text: "清空"; onClicked: playlist.clear() }
                    }
                }
                Rectangle { anchors.right: parent.right; width: 1; height: parent.height; color: Theme.line }
            }

            // 中：碟舱占位 + 曲名
            Rectangle {
                Layout.fillWidth: true
                Layout.fillHeight: true
                color: Theme.bg
                ColumnLayout {
                    anchors.centerIn: parent
                    spacing: 20
                    Rectangle {
                        Layout.alignment: Qt.AlignHCenter
                        width: 280; height: 280; radius: 140
                        color: Theme.panel2
                        border.color: Theme.line
                        border.width: 1
                        Rectangle {
                            anchors.centerIn: parent
                            width: 90; height: 90; radius: 45
                            color: Theme.panel
                            border.color: Theme.gold
                            border.width: 1
                        }
                        Text {
                            anchors.centerIn: parent
                            text: "JT"
                            color: Theme.gold
                            font.family: Theme.uiFont
                            font.pixelSize: 22
                            font.letterSpacing: 4
                            font.bold: true
                        }
                    }
                    Text {
                        Layout.alignment: Qt.AlignHCenter
                        text: app.currentTitle !== "" ? app.currentTitle : "未选择曲目"
                        color: Theme.ink
                        font.family: Theme.uiFont
                        font.pixelSize: 20
                        font.weight: Font.DemiBold
                        elide: Text.ElideMiddle
                        Layout.maximumWidth: 480
                    }
                    Text {
                        Layout.alignment: Qt.AlignHCenter
                        text: "拖拽音频文件到窗口即可添加播放"
                        color: Theme.muted
                        font.family: Theme.uiFont
                        font.pixelSize: 12
                    }
                }
            }

            // 右：歌词占位
            Rectangle {
                Layout.preferredWidth: Theme.sideWidth
                Layout.fillHeight: true
                color: Theme.panel
                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: 12
                    spacing: 8
                    Text {
                        text: "歌词 LYRICS"
                        color: Theme.muted
                        font.family: Theme.uiFont
                        font.pixelSize: 10
                        font.letterSpacing: 2
                    }
                    Item { Layout.fillHeight: true }
                    Text {
                        Layout.alignment: Qt.AlignHCenter
                        text: "歌词功能阶段5接入"
                        color: Theme.muted
                        font.family: Theme.uiFont
                        font.pixelSize: 12
                    }
                    Item { Layout.fillHeight: true }
                }
                Rectangle { anchors.left: parent.left; width: 1; height: parent.height; color: Theme.line }
            }
        }

        // ---- 底栏控制 ----
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: Theme.bottomHeight
            color: Theme.panel
            Rectangle { anchors.top: parent.top; width: parent.width; height: 1; color: Theme.line }
            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 16
                anchors.rightMargin: 16
                spacing: 12

                Button { text: "上一首"; onClicked: app.playPrevious() }
                Button {
                    text: player.playing ? "暂停" : "播放"
                    onClicked: app.togglePlayPause()
                }
                Button { text: "下一首"; onClicked: app.playNext() }
                Button {
                    text: window.repeatLabel()
                    onClicked: app.cycleRepeatMode()
                }

                Text {
                    text: window.fmt(player.position)
                    color: Theme.signal
                    font.family: Theme.monoFont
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
                    color: Theme.muted
                    font.family: Theme.monoFont
                    font.pixelSize: 13
                }

                Text { text: "音量"; color: Theme.muted; font.family: Theme.uiFont; font.pixelSize: 12 }
                Slider {
                    Layout.preferredWidth: 110
                    from: 0; to: 1
                    value: player.volume
                    onMoved: player.volume = value
                }
                Text {
                    text: Math.round(player.volume * 100) + "%"
                    color: Theme.signal
                    font.family: Theme.monoFont
                    font.pixelSize: 13
                    Layout.preferredWidth: 42
                }
            }
        }
    }
}
