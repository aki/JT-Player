import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import QtQuick.Window
import JTPlayer 1.0

// 界面按 JS 版（Electron）截图重构：
// 顶栏（标语 / 正在播放 / 状态）+ 左列表 + 中央歌词大屏（封面模糊背景）
// + 右 CD 舱/属性/双表盘/频谱 + 中央下方双条电平与波形 + 底栏（控制键居中）。
// 性能：仪表 30fps 且仅播放+窗口可见时刷新，暂停/隐藏即停并归零。
ApplicationWindow {
    id: window
    width: 1440
    height: 860
    minimumWidth: 1100
    minimumHeight: 680
    visible: true
    title: "JT Player"
    color: Theme.bg

    property var selectedRows: []
    property int anchorRow: -1
    property double discAngle: 0
    property bool searchVisible: false
    function clamp(v, lo, hi) { return Math.max(lo, Math.min(hi, v)) }
    function fmt(sec) {
        if (!isFinite(sec) || sec < 0) sec = 0
        var m = Math.floor(sec / 60)
        var s = Math.floor(sec % 60)
        return m + ":" + (s < 10 ? "0" : "") + s
    }
    function fmt2(sec) { // 00:29 形式（底栏大时间）
        if (!isFinite(sec) || sec < 0) sec = 0
        var m = Math.floor(sec / 60)
        var s = Math.floor(sec % 60)
        return (m < 10 ? "0" : "") + m + ":" + (s < 10 ? "0" : "") + s
    }
    function pad2(n) { return (n < 10 ? "0" : "") + n }
    function repeatLabel() {
        if (app.repeatMode === 1) return "↻ 单曲"
        if (app.repeatMode === 2) return "⇄ 随机"
        return "↻ 列表"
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
    function resetMeters() {
        vuStrip.reset()
        analogVuL.reset()
        analogVuR.reset()
        spectrum.reset()
        wave.progress = player.duration > 0 ? player.position / player.duration : 0
    }

    // 机架按钮：凹槽底 + 细边框 + 按下高亮
    component RackButton: Button {
        id: rb
        property bool accentBorder: false
        font.family: Theme.uiFont
        font.pixelSize: 12
        contentItem: Text {
            text: rb.text
            color: rb.enabled ? (rb.down ? Theme.signal : Theme.ink) : Theme.muted
            font: rb.font
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
        }
        background: Rectangle {
            color: rb.down ? Theme.bg : Theme.panel2
            border.color: rb.accentBorder ? Theme.accent
                          : (rb.down ? Theme.signal : Theme.line)
            border.width: 1
            implicitHeight: 32
            implicitWidth: 64
        }
    }
    component PanelLabel: Text {
        color: Theme.muted
        font.family: Theme.uiFont
        font.pixelSize: 10
        font.letterSpacing: 2
    }
    component Badge: Rectangle {
        property string text: ""
        property color fg: Theme.signal
        implicitWidth: badgeText.implicitWidth + 12
        implicitHeight: 18
        color: "transparent"
        border.color: fg
        border.width: 1
        Text {
            id: badgeText
            anchors.centerIn: parent
            text: parent.text
            color: parent.fg
            font.family: Theme.monoFont
            font.pixelSize: 10
        }
    }
    component MetaRow: RowLayout {
        property string label: ""
        property string value: "—"
        property color valueColor: Theme.ink
        Layout.fillWidth: true
        spacing: 8
        Text {
            text: label
            color: Theme.muted
            font.family: Theme.uiFont
            font.pixelSize: 11
            Layout.preferredWidth: 58
        }
        Text {
            text: value
            color: valueColor
            font.family: Theme.uiFont
            font.pixelSize: 12
            elide: Text.ElideRight
            horizontalAlignment: Text.AlignRight
            Layout.fillWidth: true
        }
    }

    // 仪表刷新 30fps：仅播放中且窗口可见时跑；暂停/最小化/隐藏立即停（省 CPU）
    Timer {
        interval: 33
        repeat: true
        running: player.playing && window.visible
                 && window.visibility !== Window.Minimized
        onTriggered: {
            var lv = player.getLevels()
            vuStrip.levelL = lv[0]
            vuStrip.levelR = lv[1]
            analogVuL.level = lv[0]
            analogVuR.level = lv[1]
            spectrum.values = player.getSpectrum(32)
            wave.progress = player.duration > 0
                ? player.positionNow() / player.duration : 0
            window.discAngle = (window.discAngle + 1.5) % 360
        }
    }
    Connections {
        target: player
        function onFileChanged() { waveform.scan(player.currentPath) }
        function onStateChanged() { if (!player.playing) window.resetMeters() }
    }
    Component.onCompleted: waveform.scan(player.currentPath)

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

        // ---- 顶栏：标语 / 正在播放（红，居中）/ 状态 ----
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: 30
            color: Theme.panel
            Text {
                anchors.left: parent.left
                anchors.leftMargin: 12
                anchors.verticalCenter: parent.verticalCenter
                text: "● JT Player  静听HiFi音乐，享HiFi人生。"
                color: Theme.muted
                font.family: Theme.uiFont
                font.pixelSize: 11
            }
            Text {
                anchors.centerIn: parent
                width: Math.min(parent.width * 0.44, 560)
                horizontalAlignment: Text.AlignHCenter
                elide: Text.ElideMiddle
                text: player.errorString !== "" ? player.errorString
                      : (app.currentTitle !== ""
                         ? "正在播放：" + app.currentTitle
                           + (app.currentArtist !== "" ? " - " + app.currentArtist : "")
                         : "")
                color: Theme.accent
                font.family: Theme.uiFont
                font.pixelSize: 12
                font.bold: true
            }
            Text {
                anchors.right: parent.right
                anchors.rightMargin: 12
                anchors.verticalCenter: parent.verticalCenter
                text: player.playing ? "● PLAYING"
                      : (app.currentTitle !== "" ? "● PAUSED" : "● READY")
                color: player.playing ? Theme.signal : Theme.muted
                font.family: Theme.monoFont
                font.pixelSize: 11
                font.letterSpacing: 2
            }
            Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: Theme.line }
        }

        // ---- 主区域三栏 ----
        RowLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: 0

            // 左：当前曲目卡 + 播放列表
            Rectangle {
                Layout.preferredWidth: window.clamp(window.width * 0.18, 252, 300)
                Layout.minimumWidth: 252
                Layout.maximumWidth: 300
                Layout.fillHeight: true
                color: Theme.panel
                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: 12
                    spacing: 10

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10
                        Rectangle {
                            Layout.preferredWidth: 58
                            Layout.preferredHeight: 58
                            color: Theme.panel2
                            border.color: Theme.line
                            border.width: 1
                            Image {
                                anchors.fill: parent
                                anchors.margins: 1
                                source: player.coverUrl
                                sourceSize.width: 116
                                sourceSize.height: 116
                                fillMode: Image.PreserveAspectCrop
                                asynchronous: true
                                visible: player.coverPath !== ""
                            }
                            Text {
                                anchors.centerIn: parent
                                visible: player.coverPath === ""
                                text: "JT"
                                color: Theme.gold
                                font.family: Theme.uiFont
                                font.pixelSize: 16
                                font.bold: true
                            }
                        }
                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 3
                            Text {
                                Layout.fillWidth: true
                                text: app.currentTitle !== "" ? app.currentTitle : "未选择曲目"
                                color: Theme.signal
                                font.family: Theme.uiFont
                                font.pixelSize: 15
                                font.bold: true
                                elide: Text.ElideRight
                            }
                            Text {
                                Layout.fillWidth: true
                                text: app.currentArtist !== "" ? app.currentArtist : "—"
                                color: Theme.muted
                                font.family: Theme.uiFont
                                font.pixelSize: 12
                                elide: Text.ElideRight
                            }
                            RowLayout {
                                spacing: 5
                                Badge {
                                    visible: player.lossless
                                    text: "HI-FI 无损"
                                    fg: Theme.gold
                                }
                                Badge {
                                    visible: player.formatName !== ""
                                    text: player.formatName
                                }
                                Badge {
                                    visible: player.sampleRate > 0
                                    text: (player.sampleRate / 1000).toFixed(1) + "kHz"
                                    fg: Theme.muted
                                }
                            }
                        }
                    }

                    Rectangle { Layout.fillWidth: true; height: 1; color: Theme.line }

                    // 列表表头
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 6
                        PanelLabel { text: "#"; Layout.preferredWidth: 26 }
                        PanelLabel { text: "歌名"; Layout.fillWidth: true }
                        PanelLabel { text: "歌手"; Layout.preferredWidth: 58 }
                        PanelLabel {
                            text: "时长"
                            Layout.preferredWidth: 42
                            horizontalAlignment: Text.AlignRight
                        }
                    }

                    ListView {
                        id: listView
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        clip: true
                        reuseItems: true
                        cacheBuffer: 200
                        model: playlist
                        currentIndex: playlist.currentRow
                        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

                        delegate: Rectangle {
                            id: rowItem
                            required property int index
                            required property string title
                            required property string artist
                            required property double duration
                            required property bool isCurrent
                            width: listView.width
                            height: 34
                            color: rowItem.isCurrent ? "#3A1218"
                                   : (window.isSelected(index) ? Theme.panel2
                                      : "transparent")
                            Rectangle {
                                visible: rowItem.isCurrent
                                width: 3; height: parent.height
                                color: Theme.accent
                            }
                            RowLayout {
                                anchors.fill: parent
                                anchors.leftMargin: 6
                                anchors.rightMargin: 2
                                spacing: 6
                                Text {
                                    text: window.pad2(rowItem.index + 1)
                                    color: rowItem.isCurrent ? Theme.accent : Theme.muted
                                    font.family: Theme.monoFont
                                    font.pixelSize: 11
                                    Layout.preferredWidth: 26
                                }
                                Text {
                                    text: rowItem.title
                                    color: rowItem.isCurrent ? Theme.ink : Theme.ink
                                    font.family: Theme.uiFont
                                    font.pixelSize: 13
                                    font.bold: rowItem.isCurrent
                                    elide: Text.ElideRight
                                    Layout.fillWidth: true
                                }
                                Text {
                                    text: rowItem.artist !== "" ? rowItem.artist : "—"
                                    color: Theme.muted
                                    font.family: Theme.uiFont
                                    font.pixelSize: 11
                                    elide: Text.ElideRight
                                    Layout.preferredWidth: 58
                                }
                                Text {
                                    text: rowItem.duration > 0
                                          ? window.fmt(rowItem.duration)
                                          : (rowItem.isCurrent && player.duration > 0
                                             ? window.fmt(player.duration) : "--:--")
                                    color: Theme.muted
                                    font.family: Theme.monoFont
                                    font.pixelSize: 11
                                    horizontalAlignment: Text.AlignRight
                                    Layout.preferredWidth: 42
                                }
                            }
                            MouseArea {
                                anchors.fill: parent
                                onClicked: function(mouse) {
                                    window.selectRow(rowItem.index, mouse.modifiers)
                                }
                                onDoubleClicked: app.playAtRow(rowItem.index)
                            }
                        }
                    }

                    TextField {
                        id: searchField
                        visible: window.searchVisible
                        Layout.fillWidth: true
                        Layout.preferredHeight: 34
                        placeholderText: "搜索歌名/歌手…"
                        color: Theme.ink
                        font.family: Theme.uiFont
                        font.pixelSize: 13
                        background: Rectangle {
                            color: Theme.panel2
                            border.color: Theme.signal
                            border.width: 1
                        }
                        onTextChanged: playlist.filter = text
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 6
                        Text {
                            text: "曲目 " + playlist.totalCount
                            color: Theme.muted
                            font.family: Theme.uiFont
                            font.pixelSize: 11
                        }
                        Item { Layout.fillWidth: true }
                        Text {
                            visible: window.selectedRows.length > 0
                            text: "删除选中"
                            color: Theme.accent
                            font.family: Theme.uiFont
                            font.pixelSize: 11
                            MouseArea {
                                anchors.fill: parent
                                anchors.margins: -4
                                onClicked: window.deleteSelected()
                            }
                        }
                    }
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 6
                        RackButton {
                            text: "搜索"; Layout.fillWidth: true
                            onClicked: {
                                window.searchVisible = !window.searchVisible
                                if (!window.searchVisible) {
                                    searchField.text = ""
                                    playlist.filter = ""
                                } else {
                                    searchField.forceActiveFocus()
                                }
                            }
                        }
                        RackButton { text: "添加"; Layout.fillWidth: true; onClicked: fileDialog.open() }
                        RackButton { text: "文件夹"; Layout.fillWidth: true; onClicked: folderDialog.open() }
                        RackButton { text: "清空"; Layout.fillWidth: true; onClicked: playlist.clear() }
                    }
                }
                Rectangle { anchors.right: parent.right; width: 1; height: parent.height; color: Theme.line }
            }

            // 中：歌词大屏 + 双条电平 + 波形
            ColumnLayout {
                Layout.fillWidth: true
                Layout.fillHeight: true
                Layout.minimumWidth: 420
                spacing: 0

                Rectangle {
                    id: stage
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    color: "#0B0B0E"
                    clip: true

                    // 封面背景：预缩放小图拉伸（天然模糊）+ 压暗，不做实时模糊滤镜
                    Image {
                        anchors.fill: parent
                        source: player.coverUrl
                        sourceSize.width: 640
                        sourceSize.height: 640
                        fillMode: Image.PreserveAspectCrop
                        asynchronous: true
                        cache: true
                        opacity: 0.55
                        visible: player.coverPath !== ""
                    }
                    Rectangle {
                        anchors.fill: parent
                        gradient: Gradient {
                            GradientStop { position: 0.0; color: "#66000000" }
                            GradientStop { position: 0.5; color: "#99000000" }
                            GradientStop { position: 1.0; color: "#CC000000" }
                        }
                    }

                    Rectangle {
                        anchors.top: parent.top
                        anchors.left: parent.left
                        anchors.margins: 12
                        width: sourceTag.implicitWidth + 16
                        height: 22
                        color: "#AA12141A"
                        border.color: Theme.line
                        border.width: 1
                        Text {
                            id: sourceTag
                            anchors.centerIn: parent
                            text: lyrics.hasLyrics ? lyrics.sourceLabel : "无本地歌词"
                            color: Theme.muted
                            font.family: Theme.uiFont
                            font.pixelSize: 11
                        }
                    }
                    Rectangle {
                        anchors.bottom: parent.bottom
                        anchors.right: parent.right
                        anchors.margins: 12
                        width: stateTag.implicitWidth + 16
                        height: 22
                        visible: app.currentTitle !== ""
                        color: "#AA12141A"
                        border.color: Theme.line
                        border.width: 1
                        Text {
                            id: stateTag
                            anchors.centerIn: parent
                            text: player.playing ? "PLAYING" : "PAUSE"
                            color: player.playing ? Theme.signal : Theme.muted
                            font.family: Theme.monoFont
                            font.pixelSize: 10
                            font.letterSpacing: 2
                        }
                    }

                    ListView {
                        id: lyricView
                        anchors.fill: parent
                        anchors.topMargin: 24
                        anchors.bottomMargin: 24
                        anchors.leftMargin: 40
                        anchors.rightMargin: 40
                        clip: true
                        reuseItems: true
                        cacheBuffer: 300
                        visible: lyrics.hasLyrics
                        model: lyrics
                        currentIndex: lyrics.currentIndex
                        highlightRangeMode: ListView.ApplyRange
                        preferredHighlightBegin: height / 2 - 22
                        preferredHighlightEnd: height / 2 + 22
                        highlightMoveDuration: 300
                        highlight: Item {}
                        delegate: Item {
                            id: lyricRow
                            required property int index
                            required property string text
                            required property double time
                            required property bool isCurrent
                            width: lyricView.width
                            height: lyricText.implicitHeight + 14
                            Text {
                                id: lyricText
                                anchors.centerIn: parent
                                width: parent.width
                                text: lyricRow.text
                                horizontalAlignment: Text.AlignHCenter
                                wrapMode: Text.Wrap
                                color: lyricRow.isCurrent ? Theme.signal : "#D8D5CF"
                                opacity: lyricRow.isCurrent ? 1.0
                                         : Math.max(0.30,
                                                    0.85 - Math.abs(lyricRow.index
                                                                    - lyrics.currentIndex) * 0.09)
                                font.family: Theme.uiFont
                                font.pixelSize: lyricRow.isCurrent ? 27 : 17
                                font.bold: lyricRow.isCurrent
                                Behavior on font.pixelSize {
                                    NumberAnimation { duration: 180 }
                                }
                            }
                            MouseArea {
                                anchors.fill: parent
                                onClicked: player.seek(lyricRow.time)
                            }
                        }
                    }

                    ColumnLayout {
                        anchors.centerIn: parent
                        width: Math.min(parent.width - 80, 640)
                        spacing: 10
                        visible: !lyrics.hasLyrics
                        Text {
                            Layout.fillWidth: true
                            text: app.currentTitle !== "" ? app.currentTitle : "JT Player"
                            color: Theme.ink
                            font.family: Theme.uiFont
                            font.pixelSize: 30
                            font.bold: true
                            horizontalAlignment: Text.AlignHCenter
                            elide: Text.ElideMiddle
                        }
                        Text {
                            Layout.fillWidth: true
                            visible: app.currentArtist !== ""
                            text: app.currentArtist
                            color: Theme.muted
                            font.family: Theme.uiFont
                            font.pixelSize: 16
                            horizontalAlignment: Text.AlignHCenter
                            elide: Text.ElideMiddle
                        }
                        Text {
                            Layout.fillWidth: true
                            text: app.currentTitle !== ""
                                  ? "无歌词（同名 .lrc 放在歌曲旁自动加载）"
                                  : "添加文件或拖拽歌曲到窗口开始播放"
                            color: Theme.muted
                            font.family: Theme.uiFont
                            font.pixelSize: 13
                            horizontalAlignment: Text.AlignHCenter
                        }
                    }
                }

                // 双条电平
                Rectangle {
                    Layout.fillWidth: true
                    color: Theme.panel
                    implicitHeight: 86
                    ColumnLayout {
                        anchors.fill: parent
                        anchors.leftMargin: 14
                        anchors.rightMargin: 14
                        anchors.topMargin: 6
                        anchors.bottomMargin: 8
                        spacing: 4
                        RowLayout {
                            Layout.fillWidth: true
                            PanelLabel { text: "POWER · DUAL VU METERS"; color: Theme.signal }
                            Item { Layout.fillWidth: true }
                            PanelLabel { text: "HI-RES · BALLISTIC" }
                        }
                        LevelMeter {
                            id: vuStrip
                            Layout.fillWidth: true
                            Layout.fillHeight: true
                        }
                    }
                    Rectangle { anchors.top: parent.top; width: parent.width; height: 1; color: Theme.line }
                }

                // 波形进度
                Rectangle {
                    Layout.fillWidth: true
                    color: Theme.panel
                    implicitHeight: 92
                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: 14
                        anchors.rightMargin: 14
                        anchors.topMargin: 8
                        anchors.bottomMargin: 8
                        spacing: 10
                        Text {
                            text: window.fmt2(player.position)
                            color: Theme.signal
                            font.family: Theme.monoFont
                            font.pixelSize: 13
                            Layout.preferredWidth: 48
                        }
                        Waveform {
                            id: wave
                            Layout.fillWidth: true
                            Layout.fillHeight: true
                            peaks: waveform.peaks
                            scanning: waveform.scanning
                            onSeekRequested: function(ratio) {
                                if (player.duration > 0)
                                    player.seek(ratio * player.duration)
                            }
                        }
                        Text {
                            text: window.fmt2(player.duration)
                            color: Theme.muted
                            font.family: Theme.monoFont
                            font.pixelSize: 13
                            horizontalAlignment: Text.AlignRight
                            Layout.preferredWidth: 48
                        }
                    }
                    Rectangle { anchors.top: parent.top; width: parent.width; height: 1; color: Theme.line }
                }
            }

            // 右：CD 舱 + 属性 + 双表盘 + 频谱
            Rectangle {
                Layout.preferredWidth: window.clamp(window.width * 0.20, 276, 330)
                Layout.minimumWidth: 276
                Layout.maximumWidth: 330
                Layout.fillHeight: true
                color: Theme.panel
                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: 14
                    spacing: 10

                    RowLayout {
                        Layout.fillWidth: true
                        PanelLabel { text: "● CD-CHAMBER / MASTER"; color: Theme.signal }
                        Item { Layout.fillWidth: true }
                        PanelLabel { text: "LASER READING" }
                    }
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 12
                        DiscBay {
                            Layout.preferredWidth: 122
                            Layout.preferredHeight: 122
                            angle: window.discAngle
                            spinning: player.playing
                        }
                        Rectangle {
                            Layout.fillWidth: true
                            Layout.preferredHeight: 122
                            color: Theme.panel2
                            border.color: Theme.line
                            border.width: 1
                            Image {
                                anchors.fill: parent
                                anchors.margins: 1
                                source: player.coverUrl
                                sourceSize.width: 300
                                sourceSize.height: 300
                                fillMode: Image.PreserveAspectCrop
                                asynchronous: true
                                visible: player.coverPath !== ""
                            }
                            Text {
                                anchors.centerIn: parent
                                visible: player.coverPath === ""
                                text: "无封面"
                                color: Theme.muted
                                font.family: Theme.uiFont
                                font.pixelSize: 12
                            }
                        }
                    }
                    RowLayout {
                        spacing: 6
                        Badge {
                            visible: player.formatName !== ""
                            text: player.formatName
                        }
                        Badge {
                            visible: player.formatName !== ""
                            text: player.lossless ? "lossless" : "lossy"
                            fg: player.lossless ? Theme.ok : Theme.muted
                        }
                        Badge {
                            visible: player.sampleRate > 0
                            text: player.sampleRate + ""
                            fg: Theme.muted
                        }
                        Badge {
                            visible: player.bitDepth > 0
                            text: player.bitDepth + "bit"
                            fg: Theme.muted
                        }
                    }

                    Rectangle { Layout.fillWidth: true; height: 1; color: Theme.line }
                    RowLayout {
                        Layout.fillWidth: true
                        PanelLabel { text: "● AUDIO METADATA"; color: Theme.gold }
                        Item { Layout.fillWidth: true }
                        PanelLabel { text: "MASTER" }
                    }
                    MetaRow {
                        label: "曲目名称"
                        value: app.currentTitle !== "" ? app.currentTitle : "—"
                    }
                    MetaRow {
                        label: "主要歌手"
                        value: app.currentArtist !== "" ? app.currentArtist : "—"
                    }
                    MetaRow {
                        label: "所属专辑"
                        value: lyrics.album !== "" ? lyrics.album : "—"
                    }
                    MetaRow {
                        label: "音频编码"
                        value: player.formatName !== "" ? player.formatName : "—"
                        valueColor: Theme.signal
                    }
                    MetaRow {
                        label: "采样频率"
                        value: player.sampleRate > 0 ? player.sampleRate + " Hz" : "—"
                        valueColor: Theme.gold
                    }
                    MetaRow {
                        label: "码率 / 位深"
                        value: (player.bitrateKbps > 0 ? player.bitrateKbps + " kbps" : "—")
                               + (player.bitDepth > 0 ? " · " + player.bitDepth + "-bit" : "")
                        valueColor: Theme.signal
                    }
                    MetaRow { label: "播放设备"; value: "系统默认" }
                    MetaRow {
                        label: "无损状态"
                        value: player.formatName === "" ? "—"
                               : (player.lossless ? "LOSSLESS" : "LOSSY")
                    }
                    Text {
                        Layout.fillWidth: true
                        text: "DSP: 32-BIT FLOAT / VOCAL / EQ（阶段4）"
                        color: Theme.muted
                        font.family: Theme.monoFont
                        font.pixelSize: 10
                        elide: Text.ElideRight
                    }

                    Rectangle { Layout.fillWidth: true; height: 1; color: Theme.line }
                    RowLayout {
                        Layout.fillWidth: true
                        PanelLabel { text: "● DUAL ANALOG VU"; color: Theme.signal }
                        Item { Layout.fillWidth: true }
                        PanelLabel { text: "L / R STEREO" }
                    }
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10
                        AnalogVu {
                            id: analogVuL
                            Layout.fillWidth: true
                            Layout.preferredHeight: 96
                        }
                        AnalogVu {
                            id: analogVuR
                            Layout.fillWidth: true
                            Layout.preferredHeight: 96
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        PanelLabel { text: "● RTA SPECTRUM"; color: Theme.signal }
                        Item { Layout.fillWidth: true }
                        PanelLabel { text: "32-BAND · 20Hz-20kHz" }
                    }
                    Spectrum {
                        id: spectrum
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        Layout.minimumHeight: 80
                    }
                }
                Rectangle { anchors.left: parent.left; width: 1; height: parent.height; color: Theme.line }
            }
        }

        // ---- 底栏：左信息 / 中央控制键（真居中）/ 右音量 ----
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: 64
            color: Theme.panel
            Rectangle { anchors.top: parent.top; width: parent.width; height: 1; color: Theme.line }

            RowLayout {
                anchors.left: parent.left
                anchors.leftMargin: 16
                anchors.verticalCenter: parent.verticalCenter
                spacing: 10
                RackButton {
                    text: "VOCAL"
                    accentBorder: true
                    enabled: false
                    Layout.preferredWidth: 62
                    Layout.preferredHeight: 30
                }
                RackButton {
                    text: "EQ"
                    accentBorder: true
                    enabled: false
                    Layout.preferredWidth: 48
                    Layout.preferredHeight: 30
                }
                Text {
                    text: "TRACK " + window.pad2(Math.max(0, playlist.currentIndex + 1))
                          + " / " + window.pad2(playlist.totalCount)
                    color: Theme.muted
                    font.family: Theme.monoFont
                    font.pixelSize: 12
                }
                Text {
                    text: window.fmt2(player.position)
                    color: Theme.signal
                    font.family: Theme.monoFont
                    font.pixelSize: 24
                    font.bold: true
                }
                Text {
                    visible: player.bitrateKbps > 0
                    text: player.bitrateKbps + " KBPS " + player.formatName
                    color: Theme.gold
                    font.family: Theme.monoFont
                    font.pixelSize: 12
                }
            }

            RowLayout {
                anchors.centerIn: parent
                spacing: 10
                RackButton {
                    text: "⏮"
                    Layout.preferredWidth: 52
                    Layout.preferredHeight: 38
                    font.pixelSize: 16
                    onClicked: app.playPrevious()
                }
                RackButton {
                    text: player.playing ? "❚❚" : "▶"
                    Layout.preferredWidth: 58
                    Layout.preferredHeight: 44
                    font.pixelSize: 18
                    onClicked: app.togglePlayPause()
                }
                RackButton {
                    text: "⏭"
                    Layout.preferredWidth: 52
                    Layout.preferredHeight: 38
                    font.pixelSize: 16
                    onClicked: app.playNext()
                }
                RackButton {
                    text: window.repeatLabel()
                    Layout.preferredWidth: 72
                    Layout.preferredHeight: 38
                    onClicked: app.cycleRepeatMode()
                }
            }

            RowLayout {
                anchors.right: parent.right
                anchors.rightMargin: 16
                anchors.verticalCenter: parent.verticalCenter
                spacing: 8
                ColumnLayout {
                    spacing: 2
                    PanelLabel { text: "VOLUME" }
                    Slider {
                        Layout.preferredWidth: 140
                        Layout.preferredHeight: 22
                        from: 0; to: 1
                        value: player.volume
                        onMoved: player.volume = value
                    }
                }
                Text {
                    text: Math.round(player.volume * 100) + ""
                    color: Theme.signal
                    font.family: Theme.monoFont
                    font.pixelSize: 14
                    Layout.preferredWidth: 34
                    horizontalAlignment: Text.AlignRight
                }
            }
        }
    }
}
